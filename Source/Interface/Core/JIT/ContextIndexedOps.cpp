// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "VectorState.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace FEXCore::CPU::Wasm64 {
namespace {
  uint32_t ContextIndexedAccessBytes(IR::RegClass Class, IR::OpSize Size) {
    if (Class == IR::RegClass::GPR) {
      return ScalarSize(Size);
    }

    Require(Class == IR::RegClass::FPR, "Wasm64 context indexed access does not support register class {}", static_cast<uint32_t>(Class));
    switch (Size) {
    case IR::OpSize::i8Bit: return 1;
    case IR::OpSize::i16Bit: return 2;
    case IR::OpSize::i32Bit: return 4;
    case IR::OpSize::i64Bit: return 8;
    case IR::OpSize::i128Bit: return 16;
    case IR::OpSize::i256Bit: Require(false, "Wasm64 context indexed access does not support FPR256"); return 0;
    default: Require(false, "Wasm64 context indexed access does not support FPR size {}", static_cast<uint8_t>(Size)); return 0;
    }
  }

  void ValidateContextIndexedBase(uint32_t BaseOffset, uint32_t AccessBytes) {
    constexpr uint32_t CPUStateBytes = sizeof(FEXCore::Core::CPUState);
    Require(BaseOffset <= CPUStateBytes && AccessBytes <= CPUStateBytes - BaseOffset,
            "Wasm64 context indexed access is outside CPUState (offset={}, size={})", BaseOffset, AccessBytes);
  }

  bool IsGPRRegister(IR::RegClass Class) {
    return Class == IR::RegClass::GPR || Class == IR::RegClass::GPRFixed;
  }

  bool IsFPRRegister(IR::RegClass Class) {
    return Class == IR::RegClass::FPR || Class == IR::RegClass::FPRFixed;
  }

  uint32_t ContextIndexedDestinationLocal(IR::Ref CodeNode, IR::RegClass Class) {
    const IR::PhysicalRegister Destination(CodeNode);
    if (Class == IR::RegClass::GPR) {
      Require(IsGPRRegister(Destination.AsRegClass()), "Wasm64 GPR LoadContextIndexed result is not a GPR local");
    } else {
      Require(Class == IR::RegClass::FPR && IsFPRRegister(Destination.AsRegClass()), "Wasm64 FPR LoadContextIndexed result is not an FPR "
                                                                                     "local");
    }
    return LocalForRegister(Destination);
  }

  void ValidateContextIndex(const IR::IRListView& IR, IR::OrderedNodeWrapper Index) {
    Require(!Index.IsInvalid(), "Wasm64 context indexed access received an invalid index");

    if (Index.IsImmediate()) {
      const IR::PhysicalRegister Register(Index);
      Require(IsGPRRegister(Register.AsRegClass()), "Wasm64 context indexed index is not a GPR");
      return;
    }

    const auto* Header = IR.GetOp<IR::IROp_Header>(Index);
    Require(Header->Size == IR::OpSize::i8Bit || Header->Size == IR::OpSize::i16Bit || Header->Size == IR::OpSize::i32Bit ||
              Header->Size == IR::OpSize::i64Bit,
            "Wasm64 context indexed index must be i8/i16/i32/i64 (got {})", static_cast<uint8_t>(Header->Size));
    if (Header->Op == IR::IROps::OP_INLINECONSTANT || Header->Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
      return;
    }

    const IR::PhysicalRegister Register(IR.GetNode(Index));
    Require(IsGPRRegister(Register.AsRegClass()), "Wasm64 context indexed index is not a GPR");
  }

  void EmitContextIndexedOffset(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Index,
                                uint32_t BaseOffset, uint32_t Stride, uint32_t AccessBytes, uint64_t GuestEntry) {
    if (Stride == 0) {
      Function.I64Const(BaseOffset);
      Function.LocalSet(WasmScratchLocal1);
      return;
    }

    EmitValue(Function, IR, Index, GuestEntry);
    if (!Index.IsImmediate()) {
      // Context indexes are unsigned GPR values. Match the native W/X register
      // view while keeping narrow IR values zero-extended.
      switch (IR.GetOp<IR::IROp_Header>(Index)->Size) {
      case IR::OpSize::i8Bit:
        Function.I64Const(0xff);
        Function.I64And();
        break;
      case IR::OpSize::i16Bit:
        Function.I64Const(0xffff);
        Function.I64And();
        break;
      case IR::OpSize::i32Bit:
        Function.I32WrapI64();
        Function.I64ExtendI32U();
        break;
      case IR::OpSize::i64Bit: break;
      default:
        ERROR_AND_DIE_FMT("Wasm64 context indexed index has unsupported size {}", static_cast<uint8_t>(IR.GetOp<IR::IROp_Header>(Index)->Size));
      }
    }

    Function.LocalSet(WasmScratchLocal0);
    constexpr uint64_t CPUStateBytes = sizeof(FEXCore::Core::CPUState);
    const uint64_t MaximumIndex = (CPUStateBytes - AccessBytes - BaseOffset) / Stride;
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(MaximumIndex);
    Function.I64GtU();
    Function.If();
    Function.Unreachable();
    Function.End();

    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(Stride);
    Function.I64Mul();
    Function.I64Const(BaseOffset);
    Function.I64Add();
    Function.LocalSet(WasmScratchLocal1);
  }

  void EmitContextIndexedLoad(CodeEmitter::FunctionEmitter& Function, IR::RegClass Class, IR::OpSize Size, uint32_t DestinationLocal) {
    if (Class == IR::RegClass::GPR) {
      Function.LocalGet(WasmStateParameter);
      Function.LocalGet(WasmScratchLocal1);
      Function.I64Add();
      EmitContextLoad(Function, 0, Size);
      Function.LocalSet(DestinationLocal);
      return;
    }

    if (Size == IR::OpSize::i128Bit) {
      Function.LocalGet(WasmStateParameter);
      Function.LocalGet(WasmScratchLocal1);
      Function.I64Add();
      Require(Function.V128Load(0, 0), "Wasm64 could not encode an FPR i128 indexed context load");
      Function.LocalSet(DestinationLocal);
      return;
    }

    Function.V128Const(std::array<uint8_t, 16> {});
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Add();
    switch (Size) {
    case IR::OpSize::i8Bit: Require(Function.I64Load8U(0), "Wasm64 could not encode an FPR i8 indexed context load"); break;
    case IR::OpSize::i16Bit: Require(Function.I64Load16U(0), "Wasm64 could not encode an FPR i16 indexed context load"); break;
    case IR::OpSize::i32Bit: Require(Function.I64Load32U(0), "Wasm64 could not encode an FPR i32 indexed context load"); break;
    case IR::OpSize::i64Bit: Require(Function.I64Load(0), "Wasm64 could not encode an FPR i64 indexed context load"); break;
    default: Require(false, "Wasm64 FPR LoadContextIndexed cannot load size {}", static_cast<uint8_t>(Size)); return;
    }
    Require(Function.I64x2ReplaceLane(0), "Wasm64 could not zero-extend an FPR indexed context low lane");
    Function.LocalSet(DestinationLocal);
  }

  uint32_t ContextIndexedValueBytes(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, IR::RegClass Class) {
    Require(!Value.IsInvalid(), "Wasm64 context indexed store received an invalid value");
    if (Value.IsImmediate()) {
      const IR::PhysicalRegister Register(Value);
      if (Class == IR::RegClass::GPR) {
        Require(IsGPRRegister(Register.AsRegClass()), "Wasm64 GPR context indexed store value is not a GPR");
        return sizeof(uint64_t);
      }

      Require(Class == IR::RegClass::FPR && IsFPRRegister(Register.AsRegClass()), "Wasm64 FPR context indexed store value is not an FPR");
      return 16;
    }

    const auto* Header = IR.GetOp<IR::IROp_Header>(Value);
    const uint32_t ValueBytes = ContextIndexedAccessBytes(Class, Header->Size);
    if (Header->Op == IR::IROps::OP_INLINECONSTANT || Header->Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
      return ValueBytes;
    }

    const IR::PhysicalRegister Register(IR.GetNode(Value));
    if (Class == IR::RegClass::GPR) {
      Require(IsGPRRegister(Register.AsRegClass()), "Wasm64 GPR context indexed store value is not a GPR");
    } else {
      Require(Class == IR::RegClass::FPR && IsFPRRegister(Register.AsRegClass()), "Wasm64 FPR context indexed store value is not an FPR");
    }
    return ValueBytes;
  }

  void EmitContextIndexedStoreAddress(CodeEmitter::FunctionEmitter& Function) {
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Add();
  }

  void EmitContextIndexedGPRStore(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Value,
                                  IR::OpSize Size, uint32_t AccessBytes, uint32_t SourceBytes, uint64_t GuestEntry) {
    EmitContextIndexedStoreAddress(Function);
    EmitValue(Function, IR, Value, GuestEntry);
    if (SourceBytes < AccessBytes && SourceBytes < sizeof(uint64_t)) {
      Function.I64Const(static_cast<int64_t>(LowBitsMask(SourceBytes * 8)));
      Function.I64And();
    }
    EmitContextStore(Function, 0, Size);
  }

  void EmitContextIndexedFPRStore(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Value,
                                  IR::OpSize Size, uint32_t AccessBytes, uint32_t SourceBytes) {
    EmitContextIndexedStoreAddress(Function);
    if (Size == IR::OpSize::i128Bit) {
      if (SourceBytes == 16) {
        EmitFPRValue(Function, IR, Value);
      } else {
        Function.V128Const(std::array<uint8_t, 16> {});
        EmitFPRValue(Function, IR, Value);
        Require(Function.I64x2ExtractLane(0), "Wasm64 could not extract an FPR indexed store low lane");
        if (SourceBytes < sizeof(uint64_t)) {
          Function.I64Const(static_cast<int64_t>(LowBitsMask(SourceBytes * 8)));
          Function.I64And();
        }
        Require(Function.I64x2ReplaceLane(0), "Wasm64 could not zero-extend an FPR indexed store low lane");
      }
      Require(Function.V128Store(0, 0), "Wasm64 could not encode an FPR i128 indexed context store");
      return;
    }

    EmitFPRValue(Function, IR, Value);
    Require(Function.I64x2ExtractLane(0), "Wasm64 could not extract an FPR indexed store low lane");
    if (SourceBytes < AccessBytes && SourceBytes < sizeof(uint64_t)) {
      Function.I64Const(static_cast<int64_t>(LowBitsMask(SourceBytes * 8)));
      Function.I64And();
    }
    switch (Size) {
    case IR::OpSize::i8Bit: Require(Function.I64Store8(0), "Wasm64 could not encode an FPR i8 indexed context store"); break;
    case IR::OpSize::i16Bit: Require(Function.I64Store16(0), "Wasm64 could not encode an FPR i16 indexed context store"); break;
    case IR::OpSize::i32Bit: Require(Function.I64Store32(0), "Wasm64 could not encode an FPR i32 indexed context store"); break;
    case IR::OpSize::i64Bit: Require(Function.I64Store(0), "Wasm64 could not encode an FPR i64 indexed context store"); break;
    default: Require(false, "Wasm64 FPR context indexed store cannot store size {}", static_cast<uint8_t>(Size)); return;
    }
  }

  void EmitContextIndexedStore(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::RegClass Class,
                               IR::OrderedNodeWrapper Value, IR::OpSize Size, uint32_t AccessBytes, uint32_t SourceBytes, uint64_t GuestEntry) {
    if (Class == IR::RegClass::GPR) {
      EmitContextIndexedGPRStore(Function, IR, Value, Size, AccessBytes, SourceBytes, GuestEntry);
    } else {
      EmitContextIndexedFPRStore(Function, IR, Value, Size, AccessBytes, SourceBytes);
    }
  }

  bool RangesOverlap(uint64_t AStart, uint64_t AEnd, uint64_t BStart, uint64_t BEnd) {
    return AStart < BEnd && BStart < AEnd;
  }

  std::pair<uint64_t, uint64_t> ComputeContextIndexedRange(uint32_t BaseOffset, uint32_t Stride, uint32_t AccessBytes) {
    constexpr uint64_t CPUStateBytes = sizeof(FEXCore::Core::CPUState);
    if (Stride == 0) {
      return {BaseOffset, uint64_t {BaseOffset} + AccessBytes};
    }
    const uint64_t MaximumIndex = (CPUStateBytes - AccessBytes - BaseOffset) / Stride;
    return {BaseOffset, uint64_t {BaseOffset} + MaximumIndex * Stride + AccessBytes};
  }

  void EmitSyncIndexedOverlap(CodeEmitter::FunctionEmitter& Function, uint64_t RangeStart, uint64_t RangeEnd, bool Materialize) {
    constexpr uint64_t GPRStateOffset = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[0]);
    for (uint32_t Register = 0; Register < GuestGPRCount; ++Register) {
      const uint64_t Offset = GPRStateOffset + Register * sizeof(uint64_t);
      if (!RangesOverlap(RangeStart, RangeEnd, Offset, Offset + sizeof(uint64_t))) {
        continue;
      }
      Function.LocalGet(WasmStateParameter);
      if (Materialize) {
        Function.LocalGet(WasmFixedRegisterLocalBase + Register);
        Require(Function.I64Store(Offset), "Wasm64 could not store indexed-overlap guest GPR {}", Register);
      } else {
        Require(Function.I64Load(Offset), "Wasm64 could not load indexed-overlap guest GPR {}", Register);
        Function.LocalSet(WasmFixedRegisterLocalBase + Register);
      }
    }

    constexpr uint64_t PFOffset = offsetof(FEXCore::Core::CpuStateFrame, State.pf_raw);
    if (RangesOverlap(RangeStart, RangeEnd, PFOffset, PFOffset + sizeof(uint32_t))) {
      Function.LocalGet(WasmStateParameter);
      if (Materialize) {
        Function.LocalGet(WasmFixedRegisterLocalBase + GuestPFRegister);
        Require(Function.I64Store32(PFOffset), "Wasm64 could not store indexed-overlap guest PF state");
      } else {
        Require(Function.I64Load32U(PFOffset), "Wasm64 could not load indexed-overlap guest PF state");
        Function.LocalSet(WasmFixedRegisterLocalBase + GuestPFRegister);
      }
    }

    constexpr uint64_t AFOffset = offsetof(FEXCore::Core::CpuStateFrame, State.af_raw);
    if (RangesOverlap(RangeStart, RangeEnd, AFOffset, AFOffset + sizeof(uint32_t))) {
      Function.LocalGet(WasmStateParameter);
      if (Materialize) {
        Function.LocalGet(WasmFixedRegisterLocalBase + GuestAFRegister);
        Require(Function.I64Store32(AFOffset), "Wasm64 could not store indexed-overlap guest AF state");
      } else {
        Require(Function.I64Load32U(AFOffset), "Wasm64 could not load indexed-overlap guest AF state");
        Function.LocalSet(WasmFixedRegisterLocalBase + GuestAFRegister);
      }
    }

    constexpr uint64_t XMMOffset = offsetof(FEXCore::Core::CpuStateFrame, State.xmm.sse.data);
    for (uint32_t Register = 0; Register < XMMRegisterCount; ++Register) {
      const uint64_t Offset = XMMOffset + Register * VectorRegisterBytes;
      if (!RangesOverlap(RangeStart, RangeEnd, Offset, Offset + VectorRegisterBytes)) {
        continue;
      }
      Function.LocalGet(WasmStateParameter);
      if (Materialize) {
        Function.LocalGet(WasmFixedFPRLocalBase + Register);
        Require(Function.V128Store(Offset, 4), "Wasm64 could not store indexed-overlap XMM{}", Register);
      } else {
        Require(Function.V128Load(Offset, 4), "Wasm64 could not load indexed-overlap XMM{}", Register);
        Function.LocalSet(WasmFixedFPRLocalBase + Register);
      }
    }
  }
} // namespace

void EmitCheckedContextIndexedAddress(LoweringContext& Context, IR::OrderedNodeWrapper Index, uint32_t BaseOffset, uint32_t Stride,
                                      uint32_t AccessBytes) {
  ValidateContextIndexedBase(BaseOffset, AccessBytes);
  ValidateContextIndex(Context.IR, Index);
  Require(Stride != 0 && (Stride & (Stride - 1)) == 0,
          "Wasm64 checked context indexed address stride must be a positive power of two");

  EmitContextIndexedOffset(Context.Function, Context.IR, Index, BaseOffset, Stride, AccessBytes, Context.GuestEntry);
  Context.Function.LocalGet(WasmStateParameter);
  Context.Function.LocalGet(WasmScratchLocal1);
  Context.Function.I64Add();
}

void EmitContextIndexed(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp->Op == IR::IROps::OP_LOADCONTEXTINDEXED || IROp->Op == IR::IROps::OP_STORECONTEXTINDEXED, "Wasm64 context indexed emitter "
                                                                                                         "received an unsupported opcode");

  IR::RegClass Class;
  IR::OrderedNodeWrapper Index;
  IR::OrderedNodeWrapper Value;
  uint32_t BaseOffset;
  uint32_t Stride;
  uint32_t DestinationLocal = 0;
  if (IROp->Op == IR::IROps::OP_LOADCONTEXTINDEXED) {
    const auto* Load = Context.IR.GetOp<IR::IROp_LoadContextIndexed>(CodeNode);
    Class = Load->Class;
    Index = Load->Index;
    BaseOffset = Load->BaseOffset;
    Stride = Load->Stride;
    DestinationLocal = ContextIndexedDestinationLocal(CodeNode, Class);
  } else {
    const auto* Store = Context.IR.GetOp<IR::IROp_StoreContextIndexed>(CodeNode);
    Class = Store->Class;
    Index = Store->Index;
    Value = Store->Value;
    BaseOffset = Store->BaseOffset;
    Stride = Store->Stride;
  }

  const uint32_t AccessBytes = ContextIndexedAccessBytes(Class, IROp->Size);
  ValidateContextIndexedBase(BaseOffset, AccessBytes);
  ValidateContextIndex(Context.IR, Index);
  uint32_t SourceBytes = 0;
  if (IROp->Op == IR::IROps::OP_STORECONTEXTINDEXED) {
    SourceBytes = ContextIndexedValueBytes(Context.IR, Value, Class);
  }

  // Only guest register fields overlapping [RangeStart, RangeEnd) can alias the
  // dynamic context target; non-overlapping ranges (such as x87/MMX mm[]) skip
  // full 34-register spill/reload completely.
  static_assert(offsetof(FEXCore::Core::CpuStateFrame, State) == 0);
  const auto [RangeStart, RangeEnd] = ComputeContextIndexedRange(BaseOffset, Stride, AccessBytes);
  EmitSyncIndexedOverlap(Context.Function, RangeStart, RangeEnd, true);
  EmitContextIndexedOffset(Context.Function, Context.IR, Index, BaseOffset, Stride, AccessBytes, Context.GuestEntry);
  if (IROp->Op == IR::IROps::OP_LOADCONTEXTINDEXED) {
    EmitContextIndexedLoad(Context.Function, Class, IROp->Size, DestinationLocal);
    return;
  }

  EmitContextIndexedStore(Context.Function, Context.IR, Class, Value, IROp->Size, AccessBytes, SourceBytes, Context.GuestEntry);
  EmitSyncIndexedOverlap(Context.Function, RangeStart, RangeEnd, false);
}

} // namespace FEXCore::CPU::Wasm64
