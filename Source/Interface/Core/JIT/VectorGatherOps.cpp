// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr uint32_t VectorBits = 128;

  uint32_t GatherVectorBits(IR::OpSize Size, const char* Operation) {
    const uint32_t Bits = IR::OpSizeAsBits(Size);
    Require(Bits == 64 || Bits == 128, "Wasm64 {} supports only 64/128-bit result vectors (got {} bits)", Operation, Bits);
    return Bits;
  }

  uint32_t GatherElementBits(IR::OpSize Size, const char* Operation) {
    const uint32_t Bits = IR::OpSizeAsBits(Size);
    Require(Bits == 32 || Bits == 64, "Wasm64 {} supports only 32/64-bit data elements (got {} bits)", Operation, Bits);
    return Bits;
  }

  uint32_t GatherIndexBits(uint32_t Bits, const char* Operation) {
    Require(Bits == 32 || Bits == 64, "Wasm64 {} supports only 32/64-bit index elements (got {} bits)", Operation, Bits);
    return Bits;
  }

  std::optional<uint32_t> GatherDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    if (Destination.IsInvalid()) {
      Require(CodeNode->GetUses() == 0, "Wasm64 vector gather result is unallocated but still has {} uses", CodeNode->GetUses());
      return std::nullopt;
    }
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 vector gather result FPR {} is out of range", Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 vector gather fixed result FPR {} is out of range", Destination.Reg);
    } else {
      Require(false, "Wasm64 vector gather result must use an allocated or fixed FPR local");
    }
    return LocalForRegister(Destination);
  }

  void ValidateGatherFrameVectorOffset(uint32_t Offset, const char* Name) {
    constexpr uint32_t XMMBegin = offsetof(FEXCore::Core::CpuStateFrame, State.xmm.sse.data);
    constexpr uint32_t XMMBytes = sizeof(((FEXCore::Core::CPUState*)nullptr)->xmm.sse.data);
    constexpr uint32_t YMMHighBegin = offsetof(FEXCore::Core::CpuStateFrame, State.avx_high);
    constexpr uint32_t YMMHighBytes = sizeof(((FEXCore::Core::CPUState*)nullptr)->avx_high);
    const bool InXMMRange = Offset >= XMMBegin && Offset - XMMBegin <= XMMBytes - 16 && (Offset - XMMBegin) % 16 == 0;
    const bool InYMMHighRange = Offset >= YMMHighBegin && Offset - YMMHighBegin <= YMMHighBytes - 16 && (Offset - YMMHighBegin) % 16 == 0;
    Require(InXMMRange || InYMMHighRange, "Wasm64 restartable gather {} frame offset {} is not an XMM/YMM-high register", Name, Offset);
  }

  uint32_t IndexElementsPerVector(uint32_t IndexBits) {
    return VectorBits / IndexBits;
  }

  void EmitMaskActive(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Mask, uint32_t ElementBits,
                      uint8_t DataLane, const char* Operation) {
    EmitFPRValue(Function, IR, Mask);
    if (ElementBits == 32) {
      Require(Function.I32x4ExtractLane(DataLane), "Wasm64 {} could not extract mask lane {}", Operation, DataLane);
      Function.I32Const(31);
      Function.I32ShrU();
      return;
    }

    Require(Function.I64x2ExtractLane(DataLane), "Wasm64 {} could not extract mask lane {}", Operation, DataLane);
    Function.I64Const(63);
    Function.I64ShrU();
    Function.I64Eqz();
    Function.I32Eqz();
  }

  void EmitIndex(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper VectorIndex, uint32_t IndexBits,
                 uint8_t Lane, const char* Operation) {
    EmitFPRValue(Function, IR, VectorIndex);
    if (IndexBits == 32) {
      Require(Function.I32x4ExtractLane(Lane), "Wasm64 {} could not extract i32 index lane {}", Operation, Lane);
      // x86 VSIB dword indices are signed before scaling, even when the
      // effective address itself uses 64-bit arithmetic.
      Function.I64ExtendI32S();
      return;
    }

    Require(Function.I64x2ExtractLane(Lane), "Wasm64 {} could not extract i64 index lane {}", Operation, Lane);
  }

  void EmitGatherAddress(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper AddrBase,
                         IR::OrderedNodeWrapper VectorIndex, uint32_t IndexBits, uint8_t IndexLane, uint8_t OffsetScale,
                         IR::OpSize AddrSize, uint64_t GuestEntry, const char* Operation) {
    if (AddrBase.IsInvalid()) {
      Function.I64Const(0);
    } else {
      if (!AddrBase.IsImmediate()) {
        const auto* AddressHeader = IR.GetOp<IR::IROp_Header>(AddrBase);
        Require(AddressHeader->Size == IR::OpSize::i32Bit || AddressHeader->Size == IR::OpSize::i64Bit,
                "Wasm64 {} base address must be an i32/i64 GPR value", Operation);
      }
      EmitValue(Function, IR, AddrBase, GuestEntry);
    }

    EmitIndex(Function, IR, VectorIndex, IndexBits, IndexLane, Operation);
    if (OffsetScale != 1) {
      Function.I64Const(std::countr_zero(static_cast<uint32_t>(OffsetScale)));
      Function.I64Shl();
    }
    Function.I64Add();

    if (AddrSize == IR::OpSize::i32Bit) {
      // 32-bit x86 effective addresses wrap before becoming a linear-memory
      // address. Zero-extend the wrapped value for Wasm memory64.
      Function.I32WrapI64();
      Function.I64ExtendI32U();
    } else {
      Require(AddrSize == IR::OpSize::i64Bit, "Wasm64 {} supports only 32/64-bit address sizes", Operation);
    }
  }

  void EmitGatherLoad(LoweringContext& Context, IR::OpSize ElementSize, bool Restartable) {
    if (!Restartable) {
      EmitGuestMemoryLoad(Context, ElementSize);
      return;
    }

    Require(Context.SystemImports != nullptr && Context.SystemImports->MemoryLoad.has_value(),
            "Wasm64 restartable gather has no guest scalar-load import");
    const uint32_t Width = IR::OpSizeToSize(ElementSize);
    Context.Function.LocalGet(WasmStateParameter);
    Context.Function.I32Const(static_cast<int32_t>(Width));
    Context.CallImport(*Context.SystemImports->MemoryLoad);
    Context.Function.LocalSet(WasmMemoryResultLocal);
    // Begin has already materialized the instruction's inputs and published
    // RIP. Each completed lane is committed below, so fault exit must not
    // materialize stale locals over that partial architectural state.
    EmitGuestMemoryFaultCheck(Context, false);
    Context.Function.LocalGet(WasmMemoryResultLocal);
  }

  void EmitGatherReplaceLane(CodeEmitter::FunctionEmitter& Function, uint32_t ElementBits, uint8_t Lane, const char* Operation) {
    if (ElementBits == 32) {
      Function.I32WrapI64();
      Require(Function.I32x4ReplaceLane(Lane), "Wasm64 {} could not replace i32 result lane {}", Operation, Lane);
    } else {
      Require(Function.I64x2ReplaceLane(Lane), "Wasm64 {} could not replace i64 result lane {}", Operation, Lane);
    }
  }

  void EmitGather(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, IR::OrderedNodeWrapper Incoming,
                  IR::OrderedNodeWrapper Mask, IR::OrderedNodeWrapper AddrBase, IR::OrderedNodeWrapper VectorIndexLow,
                  IR::OrderedNodeWrapper VectorIndexHigh, IR::OpSize VectorIndexElementSize, uint8_t OffsetScale,
                  uint8_t DataElementOffsetStart, uint8_t IndexElementOffsetStart, IR::OpSize AddrSize, bool QPS,
                  bool Restartable = false, uint32_t DestFrameOffset = 0, uint32_t MaskFrameOffset = 0,
                  uint8_t GlobalDataLaneBase = 0) {
    const char* const Operation = QPS ? "VLoadVectorGatherMaskedQPS" : "VLoadVectorGatherMasked";
    const uint32_t ResultBits = GatherVectorBits(IROp->Size, Operation);
    const uint32_t ElementBits = GatherElementBits(IROp->ElementSize, Operation);
    const uint32_t IndexBits = GatherIndexBits(IR::OpSizeAsBits(VectorIndexElementSize), Operation);
    Require(AddrSize == IR::OpSize::i32Bit || AddrSize == IR::OpSize::i64Bit, "Wasm64 {} supports only 32/64-bit address sizes", Operation);
    Require(OffsetScale == 1 || OffsetScale == 2 || OffsetScale == 4 || OffsetScale == 8, "Wasm64 {} has invalid VSIB scale {}", Operation,
            OffsetScale);

    if (QPS) {
      Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 {} supports only 128-bit results", Operation);
      Require(IROp->ElementSize == IR::OpSize::i32Bit, "Wasm64 {} supports only 32-bit data elements", Operation);
      Require(VectorIndexElementSize == IR::OpSize::i64Bit, "Wasm64 {} requires 64-bit index elements", Operation);
    }

    if (Restartable) {
      Require(ResultBits == 128, "Wasm64 restartable gather parts must be 128-bit (got {} bits)", ResultBits);
      ValidateGatherFrameVectorOffset(DestFrameOffset, "destination");
      ValidateGatherFrameVectorOffset(MaskFrameOffset, "mask");
    }

    const uint32_t ResultLaneCount = ResultBits / ElementBits;
    const uint32_t IndicesPerVector = IndexElementsPerVector(IndexBits);
    const bool HasHighIndex = !VectorIndexHigh.IsInvalid();
    const uint32_t AvailableIndexCount = IndicesPerVector * (HasHighIndex ? 2 : 1);
    const uint32_t NumDataElements = std::min(ResultLaneCount, AvailableIndexCount);
    const std::optional<uint32_t> DestinationLocal = GatherDestinationLocal(CodeNode);

    // The destination may alias any input. Keep the partial vector in a
    // dedicated temporary until all active lanes have consumed their inputs.
    EmitFPRValue(Context.Function, Context.IR, Incoming);
    Context.Function.LocalSet(WasmSystemVectorLocal);
    if (Restartable) {
      // A later split part can target the same XMM mask as an earlier part.
      // Seed the writeback accumulator from the committed frame state so this
      // part cannot restore mask lanes already cleared by the previous part.
      Context.Function.LocalGet(WasmStateParameter);
      Require(Context.Function.V128Load(MaskFrameOffset, 4), "Wasm64 could not reload the committed gather mask");
      Context.Function.LocalSet(WasmSecondaryVectorLocal);
    }

    if (DataElementOffsetStart < NumDataElements) {
      const uint32_t LanesToProcess = NumDataElements - DataElementOffsetStart;
      Require(static_cast<uint32_t>(IndexElementOffsetStart) + LanesToProcess <= AvailableIndexCount,
              "Wasm64 {} index range exceeds its low/high index vectors", Operation);

      for (uint32_t DataLane = DataElementOffsetStart, IndexElement = IndexElementOffsetStart; DataLane < NumDataElements;
           ++DataLane, ++IndexElement) {
        const auto Lane = static_cast<uint8_t>(DataLane);
        if (Restartable) {
          Require(static_cast<uint32_t>(GlobalDataLaneBase) + DataLane < 8,
                  "Wasm64 restartable gather global data lane {} is outside a 256-bit register",
                  static_cast<uint32_t>(GlobalDataLaneBase) + DataLane);
        }
        EmitMaskActive(Context.Function, Context.IR, Mask, ElementBits, Lane, Operation);
        Context.Function.If();
        Context.Function.LocalGet(WasmSystemVectorLocal);

        const uint32_t IndexVector = IndexElement / IndicesPerVector;
        const uint8_t IndexLane = static_cast<uint8_t>(IndexElement % IndicesPerVector);
        Require(IndexVector == 0 || (IndexVector == 1 && HasHighIndex), "Wasm64 {} index lane {} requires a high index vector", Operation,
                IndexElement);
        const IR::OrderedNodeWrapper IndexValue = IndexVector == 0 ? VectorIndexLow : VectorIndexHigh;
        EmitGatherAddress(Context.Function, Context.IR, AddrBase, IndexValue, IndexBits, IndexLane, OffsetScale, AddrSize,
                          Context.GuestEntry, Operation);
        EmitGatherLoad(Context, IROp->ElementSize, Restartable);
        EmitGatherReplaceLane(Context.Function, ElementBits, Lane, Operation);
        Context.Function.LocalSet(WasmSystemVectorLocal);
        if (Restartable) {
          Context.Function.LocalGet(WasmStateParameter);
          Context.Function.LocalGet(WasmSystemVectorLocal);
          Require(Context.Function.V128Store(DestFrameOffset, 4), "Wasm64 could not commit a completed gather destination lane");

          Context.Function.LocalGet(WasmSecondaryVectorLocal);
          if (ElementBits == 32) {
            Context.Function.I32Const(0);
            Require(Context.Function.I32x4ReplaceLane(Lane), "Wasm64 could not clear a completed gather i32 mask lane");
          } else {
            Context.Function.I64Const(0);
            Require(Context.Function.I64x2ReplaceLane(Lane), "Wasm64 could not clear a completed gather i64 mask lane");
          }
          Context.Function.LocalSet(WasmSecondaryVectorLocal);
          Context.Function.LocalGet(WasmStateParameter);
          Context.Function.LocalGet(WasmSecondaryVectorLocal);
          Require(Context.Function.V128Store(MaskFrameOffset, 4), "Wasm64 could not commit a completed gather mask lane");
        }
        Context.Function.End();
      }
    }

    if (IROp->Size == IR::OpSize::i64Bit) {
      Context.Function.LocalGet(WasmSystemVectorLocal);
      Context.Function.I64Const(0);
      Require(Context.Function.I64x2ReplaceLane(1), "Wasm64 {} could not clear the upper half of its 64-bit result", Operation);
      Context.Function.LocalSet(WasmSystemVectorLocal);
    }

    if (DestinationLocal) {
      Context.Function.LocalGet(WasmSystemVectorLocal);
      Context.Function.LocalSet(*DestinationLocal);
    }
  }
} // namespace

void EmitVectorGather(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp != nullptr, "Wasm64 vector gather received null IR op");
  switch (IROp->Op) {
  case IR::IROps::OP_WASMGATHERBEGIN: {
    const auto* Op = Context.IR.GetOp<IR::IROp_WasmGatherBegin>(CodeNode);
    Require(Op != nullptr, "Wasm64 WasmGatherBegin missing payload");
    const uint32_t VectorBits = IR::OpSizeAsBits(Op->RegisterSize);
    const uint32_t ElementBits = IR::OpSizeAsBits(Op->ElementSize);
    const uint32_t IndexBits = IR::OpSizeAsBits(Op->VectorIndexElementSize);
    Require(VectorBits == 128 || VectorBits == 256, "Wasm64 gather begin has invalid vector size {}", VectorBits);
    Require(ElementBits == 32 || ElementBits == 64, "Wasm64 gather begin has invalid data element size {}", ElementBits);
    Require(IndexBits == 32 || IndexBits == 64, "Wasm64 gather begin has invalid index element size {}", IndexBits);
    Require(Op->DestRegister < 16 && Op->MaskRegister < 16, "Wasm64 gather begin has an invalid XMM register number");

    EmitMaterializeGuestRegisters(Context.Function, Context.UsedRegisters);
    EmitPublishGuestRIP(Context.Function);
    const bool IsQPS256Indices = Op->RegisterSize == IR::OpSize::i256Bit &&
                                 Op->VectorIndexElementSize == IR::OpSize::i64Bit && Op->ElementSize == IR::OpSize::i32Bit;
    if (Op->RegisterSize == IR::OpSize::i128Bit || IsQPS256Indices) {
      constexpr uint32_t YMMHighOffset = offsetof(FEXCore::Core::CpuStateFrame, State.avx_high);
      const std::array<uint8_t, 16> ZeroVector {};
      for (const uint8_t Register : {Op->DestRegister, Op->MaskRegister}) {
        Context.Function.LocalGet(WasmStateParameter);
        Context.Function.V128Const(ZeroVector);
        const uint32_t Offset = YMMHighOffset + Register * 16;
        Require(Context.Function.V128Store(Offset, 4), "Wasm64 could not clear YMM high half for gather register {}", Register);
      }
    }
    return;
  }
  case IR::IROps::OP_WASMGATHEREND: return;
  case IR::IROps::OP_VLOADVECTORGATHERMASKED: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VLoadVectorGatherMasked>(CodeNode);
    Require(Op != nullptr, "Wasm64 VLoadVectorGatherMasked missing payload");
    EmitGather(Context, CodeNode, IROp, Op->Incoming, Op->Mask, Op->AddrBase, Op->VectorIndexLow, Op->VectorIndexHigh,
               Op->VectorIndexElementSize, Op->OffsetScale, Op->DataElementOffsetStart, Op->IndexElementOffsetStart, Op->AddrSize, false);
    return;
  }
  case IR::IROps::OP_VLOADVECTORGATHERMASKEDQPS: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VLoadVectorGatherMaskedQPS>(CodeNode);
    Require(Op != nullptr, "Wasm64 VLoadVectorGatherMaskedQPS missing payload");
    EmitGather(Context, CodeNode, IROp, Op->Incoming, Op->MaskReg, Op->AddrBase, Op->VectorIndexLow, Op->VectorIndexHigh,
               IR::OpSize::i64Bit, Op->OffsetScale, 0, 0, Op->AddrSize, true);
    return;
  }
  case IR::IROps::OP_WASMVLOADVECTORGATHERMASKED: {
    const auto* Op = Context.IR.GetOp<IR::IROp_WasmVLoadVectorGatherMasked>(CodeNode);
    Require(Op != nullptr, "Wasm64 WasmVLoadVectorGatherMasked missing payload");
    EmitGather(Context, CodeNode, IROp, Op->Incoming, Op->Mask, Op->AddrBase, Op->VectorIndexLow, Op->VectorIndexHigh,
               Op->VectorIndexElementSize, Op->OffsetScale, Op->DataElementOffsetStart, Op->IndexElementOffsetStart, Op->AddrSize, false,
               true, Op->DestFrameOffset, Op->MaskFrameOffset, Op->GlobalDataLaneBase);
    return;
  }
  case IR::IROps::OP_WASMVLOADVECTORGATHERMASKEDQPS: {
    const auto* Op = Context.IR.GetOp<IR::IROp_WasmVLoadVectorGatherMaskedQPS>(CodeNode);
    Require(Op != nullptr, "Wasm64 WasmVLoadVectorGatherMaskedQPS missing payload");
    EmitGather(Context, CodeNode, IROp, Op->Incoming, Op->MaskReg, Op->AddrBase, Op->VectorIndexLow, Op->VectorIndexHigh,
               IR::OpSize::i64Bit, Op->OffsetScale, 0, 0, Op->AddrSize, true, true, Op->DestFrameOffset, Op->MaskFrameOffset,
               Op->GlobalDataLaneBase);
    return;
  }
  default: EmitUnsupported(IROp); return;
  }
}

} // namespace FEXCore::CPU::Wasm64
