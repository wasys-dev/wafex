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

  void EmitMaskActiveFromLocal(CodeEmitter::FunctionEmitter& Function, uint32_t MaskLocal, uint32_t ElementBits,
                               uint8_t DataLane, const char* Operation) {
    Function.LocalGet(MaskLocal);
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
      if (Restartable && Context.FastMem != nullptr) {
        Require(Context.SystemImports != nullptr && Context.SystemImports->MemoryLoad.has_value(),
                "Wasm64 restartable gather has no guest scalar-load import");
        for (uint32_t DataLane = DataElementOffsetStart; DataLane < NumDataElements; ++DataLane) {
          Require(static_cast<uint32_t>(GlobalDataLaneBase) + DataLane < 8,
                  "Wasm64 restartable gather global data lane {} is outside a 256-bit register",
                  static_cast<uint32_t>(GlobalDataLaneBase) + DataLane);
        }
        const uint64_t ScaleShift = std::countr_zero(static_cast<uint32_t>(OffsetScale));
        const uint64_t Packed =
          (uint64_t {DestFrameOffset} & 0xFFFFu) |
          ((uint64_t {MaskFrameOffset} & 0xFFFFu) << 16) |
          ((uint64_t {DataElementOffsetStart} & 0xFu) << 32) |
          ((uint64_t {IndexElementOffsetStart} & 0xFu) << 36) |
          ((uint64_t {NumDataElements} & 0xFu) << 40) |
          ((ElementBits == 64 ? 1ULL : 0ULL) << 44) |
          ((IndexBits == 64 ? 1ULL : 0ULL) << 45) |
          ((AddrSize == IR::OpSize::i32Bit ? 1ULL : 0ULL) << 46) |
          ((ScaleShift & 0x3ULL) << 48);
        Context.Function.LocalGet(WasmStateParameter);
        Context.Function.LocalGet(WasmSystemVectorLocal);
        if (AddrBase.IsInvalid()) {
          Context.Function.I64Const(0);
        } else {
          if (!AddrBase.IsImmediate()) {
            const auto* AddressHeader = Context.IR.GetOp<IR::IROp_Header>(AddrBase);
            Require(AddressHeader->Size == IR::OpSize::i32Bit || AddressHeader->Size == IR::OpSize::i64Bit,
                    "Wasm64 {} base address must be an i32/i64 GPR value", Operation);
          }
          EmitValue(Context.Function, Context.IR, AddrBase, Context.GuestEntry);
        }
        EmitFPRValue(Context.Function, Context.IR, VectorIndexLow);
        if (HasHighIndex) {
          EmitFPRValue(Context.Function, Context.IR, VectorIndexHigh);
        } else {
          Context.Function.V128Const(std::array<uint8_t, 16> {});
        }
        Context.Function.I64Const(static_cast<int64_t>(Packed));
        Require(Context.EmitFastMemCall(WasmFastMemKind::VectorGatherRestartable, *Context.SystemImports->MemoryLoad),
                "Wasm64 could not emit restartable gather helper call");
        Context.Function.LocalSet(WasmSystemVectorLocal);
        EmitGuestMemoryFaultCheck(Context, false);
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
        return;
      }

      for (uint32_t DataLane = DataElementOffsetStart, IndexElement = IndexElementOffsetStart; DataLane < NumDataElements;
           ++DataLane, ++IndexElement) {
        const auto Lane = static_cast<uint8_t>(DataLane);
        if (Restartable) {
          Require(static_cast<uint32_t>(GlobalDataLaneBase) + DataLane < 8,
                  "Wasm64 restartable gather global data lane {} is outside a 256-bit register",
                  static_cast<uint32_t>(GlobalDataLaneBase) + DataLane);
        }
        if (Restartable) {
          // Use the committed mask snapshot reloaded above so a later split
          // part cannot re-execute lanes cleared by an earlier part.
          EmitMaskActiveFromLocal(Context.Function, WasmSecondaryVectorLocal, ElementBits, Lane, Operation);
        } else {
          EmitMaskActive(Context.Function, Context.IR, Mask, ElementBits, Lane, Operation);
        }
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

    if (Context.HasDeferredSyscallR11) {
      EmitFlushDeferredSyscallR11(Context.Function, Context.FastMem);
    }
    if (Context.PendingCarryInvert) {
      Context.Function.LocalGet(WasmNZCVLocal);
      Context.Function.I32Const(1 << 29);
      Context.Function.I32Xor();
      Context.Function.LocalSet(WasmNZCVLocal);
      Context.PendingCarryInvert = false;
    }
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

__attribute__((minsize)) WasmCompiledInternalHelper BuildVectorGatherRestartableHelper(uint32_t FallbackLocalImport, bool UseMem32Table32) {
  CodeEmitter::FunctionType Type;
  Type.Params = {CodeEmitter::ValType::I64, CodeEmitter::ValType::V128, CodeEmitter::ValType::I64,
                 CodeEmitter::ValType::V128, CodeEmitter::ValType::V128, CodeEmitter::ValType::I64};
  Type.Results = {CodeEmitter::ValType::V128};
  CodeEmitter::FunctionEmitter Fn(
    Type.Params,
    {CodeEmitter::ValType::V128, CodeEmitter::ValType::V128, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64,
     CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I32, CodeEmitter::ValType::I32,
     CodeEmitter::ValType::I32, CodeEmitter::ValType::I64, CodeEmitter::ValType::I32, CodeEmitter::ValType::I32,
     CodeEmitter::ValType::I32, CodeEmitter::ValType::I32, CodeEmitter::ValType::I32},
    UseMem32Table32 ? CodeEmitter::FunctionEmitter::LocalLayout::FirstUse : CodeEmitter::FunctionEmitter::LocalLayout::Declared);
  if (UseMem32Table32) {
    Fn.SetAddressMode(CodeEmitter::ModuleConfig {CodeEmitter::TableIndexWidth::I32, CodeEmitter::MemoryAddressWidth::I32});
  }
  constexpr uint32_t State = 0, Incoming = 1, AddrBase = 2, IdxLo = 3, IdxHi = 4, Packed = 5;
  constexpr uint32_t Acc = 6, MaskAcc = 7, DestOff = 8, MaskOff = 9, Addr = 10, Val = 11;
  constexpr uint32_t DataStart = 12, IdxStart = 13, NumData = 14;
  constexpr uint32_t ScaleShift = 15, IsElem64 = 16, IsIdx64 = 17, IsAddr32 = 18, MaskBit = 19, IdxElem = 20;
  constexpr uint32_t FaultFlagOffset = offsetof(FEXCore::Core::CpuStateFrame, SynchronousFaultData) +
                                       offsetof(FEXCore::Core::CpuStateFrame::SynchronousFaultDataStruct, FaultToTopAndGeneratedException);

  auto UnpackI64 = [&](uint32_t Shift, uint64_t Mask, uint32_t Dst) {
    Fn.LocalGet(Packed);
    if (Shift != 0) { Fn.I64Const(Shift); Fn.I64ShrU(); }
    Fn.I64Const(static_cast<int64_t>(Mask));
    Fn.I64And();
    Fn.LocalSet(Dst);
  };
  auto UnpackI32 = [&](uint32_t Shift, uint64_t Mask, uint32_t Dst) {
    Fn.LocalGet(Packed);
    Fn.I64Const(Shift);
    Fn.I64ShrU();
    Fn.I64Const(static_cast<int64_t>(Mask));
    Fn.I64And();
    Fn.I32WrapI64();
    Fn.LocalSet(Dst);
  };

  Fn.LocalGet(Incoming);
  Fn.LocalSet(Acc);
  UnpackI64(0, 0xFFFFu, DestOff);
  UnpackI64(16, 0xFFFFu, MaskOff);
  UnpackI32(32, 0xFu, DataStart);
  UnpackI32(36, 0xFu, IdxStart);
  UnpackI32(40, 0xFu, NumData);
  UnpackI32(44, 0x1u, IsElem64);
  UnpackI32(45, 0x1u, IsIdx64);
  UnpackI32(46, 0x1u, IsAddr32);
  UnpackI64(48, 0x3u, ScaleShift);

  Fn.LocalGet(State);
  Fn.LocalGet(MaskOff);
  Fn.I64Add();
  Require(Fn.V128Load(0, 4), "Wasm64 gather helper reload mask");
  Fn.LocalSet(MaskAcc);

  auto EmitExtractIndex = [&]() {
    Fn.LocalGet(IsIdx64);
    Fn.If();
    for (uint8_t E = 0; E < 4; ++E) {
      Fn.LocalGet(IdxElem); Fn.I32Const(E); Fn.I32Eq(); Fn.If();
      Fn.LocalGet(E < 2 ? IdxLo : IdxHi);
      Require(Fn.I64x2ExtractLane(E & 1), "Wasm64 gather helper extract i64 idx");
      Fn.LocalSet(Val);
      Fn.End();
    }
    Fn.Else();
    for (uint8_t E = 0; E < 8; ++E) {
      Fn.LocalGet(IdxElem); Fn.I32Const(E); Fn.I32Eq(); Fn.If();
      Fn.LocalGet(E < 4 ? IdxLo : IdxHi);
      Require(Fn.I32x4ExtractLane(E & 3), "Wasm64 gather helper extract i32 idx");
      Fn.I64ExtendI32S();
      Fn.LocalSet(Val);
      Fn.End();
    }
    Fn.End();
    Fn.LocalGet(Val);
  };

  for (uint8_t Lane = 0; Lane < 4; ++Lane) {
    Fn.I32Const(Lane); Fn.LocalGet(DataStart); Fn.I32GeU();
    Fn.If();
    Fn.I32Const(Lane); Fn.LocalGet(NumData); Fn.I32LtU();
    Fn.If();

    Fn.LocalGet(IsElem64);
    Fn.If();
    if (Lane < 2) {
      Fn.LocalGet(MaskAcc);
      Require(Fn.I64x2ExtractLane(Lane), "Wasm64 gather helper extract i64 mask");
      Fn.I64Const(63); Fn.I64ShrU(); Fn.I32WrapI64();
      Fn.LocalSet(MaskBit);
    } else {
      Fn.I32Const(0);
      Fn.LocalSet(MaskBit);
    }
    Fn.Else();
    Fn.LocalGet(MaskAcc);
    Require(Fn.I32x4ExtractLane(Lane), "Wasm64 gather helper extract i32 mask");
    Fn.I32Const(31); Fn.I32ShrU();
    Fn.LocalSet(MaskBit);
    Fn.End();

    Fn.LocalGet(MaskBit);
    Fn.If();

    Fn.LocalGet(IdxStart);
    Fn.I32Const(Lane);
    Fn.I32Add();
    Fn.LocalGet(DataStart);
    Fn.I32Sub();
    Fn.LocalSet(IdxElem);

    Fn.LocalGet(AddrBase);
    EmitExtractIndex();
    Fn.LocalGet(ScaleShift);
    Fn.I64Shl();
    Fn.I64Add();
    Fn.LocalSet(Addr);
    Fn.LocalGet(IsAddr32);
    Fn.If();
    Fn.LocalGet(Addr); Fn.I32WrapI64(); Fn.I64ExtendI32U(); Fn.LocalSet(Addr);
    Fn.End();

    Fn.LocalGet(Addr);
    Fn.LocalGet(State);
    Fn.LocalGet(IsElem64);
    Fn.If();
    Fn.I32Const(8);
    Fn.LocalSet(MaskBit);
    Fn.Else();
    Fn.I32Const(4);
    Fn.LocalSet(MaskBit);
    Fn.End();
    Fn.LocalGet(MaskBit);
    Fn.Call(FallbackLocalImport);
    Fn.LocalSet(Val);

    Fn.LocalGet(State);
    Require(Fn.I32Load8U(FaultFlagOffset), "Wasm64 gather helper check fault flag");
    Fn.If();
    Fn.LocalGet(Acc);
    Fn.Return();
    Fn.End();

    Fn.LocalGet(IsElem64);
    Fn.If();
    if (Lane < 2) {
      Fn.LocalGet(Acc); Fn.LocalGet(Val);
      Require(Fn.I64x2ReplaceLane(Lane), "Wasm64 gather helper replace i64 acc");
      Fn.LocalSet(Acc);
    }
    Fn.Else();
    Fn.LocalGet(Acc); Fn.LocalGet(Val); Fn.I32WrapI64();
    Require(Fn.I32x4ReplaceLane(Lane), "Wasm64 gather helper replace i32 acc");
    Fn.LocalSet(Acc);
    Fn.End();

    Fn.LocalGet(State); Fn.LocalGet(DestOff); Fn.I64Add();
    Fn.LocalGet(Acc);
    Require(Fn.V128Store(0, 4), "Wasm64 gather helper commit dest");

    Fn.LocalGet(IsElem64);
    Fn.If();
    if (Lane < 2) {
      Fn.LocalGet(MaskAcc); Fn.I64Const(0);
      Require(Fn.I64x2ReplaceLane(Lane), "Wasm64 gather helper clear i64 mask");
      Fn.LocalSet(MaskAcc);
    }
    Fn.Else();
    Fn.LocalGet(MaskAcc); Fn.I32Const(0);
    Require(Fn.I32x4ReplaceLane(Lane), "Wasm64 gather helper clear i32 mask");
    Fn.LocalSet(MaskAcc);
    Fn.End();

    Fn.LocalGet(State); Fn.LocalGet(MaskOff); Fn.I64Add();
    Fn.LocalGet(MaskAcc);
    Require(Fn.V128Store(0, 4), "Wasm64 gather helper commit mask");

    Fn.End();
    Fn.End();
    Fn.End();
  }

  Fn.LocalGet(Acc);
  Fn.Return();
  const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
  return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
}

} // namespace FEXCore::CPU::Wasm64
