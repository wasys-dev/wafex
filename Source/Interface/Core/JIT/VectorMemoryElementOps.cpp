// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <cstdint>
#include <optional>

namespace FEXCore::CPU::Wasm64 {
namespace {
  uint32_t RegisterBitWidth(IR::OpSize Size, const char* Operation) {
    const uint32_t Width = IR::OpSizeAsBits(Size);
    Require(Width == 64 || Width == 128 || Width == 256, "Wasm64 {} supports only 64/128/256-bit vectors", Operation);
    return Width;
  }

  uint32_t ElementBitWidth(IR::OpSize Size, const char* Operation) {
    const uint32_t Width = IR::OpSizeAsBits(Size);
    Require(Width == 8 || Width == 16 || Width == 32 || Width == 64, "Wasm64 {} supports only 8/16/32/64-bit elements", Operation);
    return Width;
  }

  uint32_t FPRValueBitWidth(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, uint32_t PhysicalWidth,
                            const char* Operation) {
    Require(!Value.IsInvalid(), "Wasm64 {} received an invalid FPR value", Operation);
    if (Value.IsImmediate()) {
      // Physical FPR references have no IR header size. The consuming IR's
      // register size determines whether its paired high-half local is live.
      return PhysicalWidth;
    }

    const uint32_t Width = IR::OpSizeAsBits(IR.GetOp<IR::IROp_Header>(Value)->Size);
    Require(Width == 8 || Width == 16 || Width == 32 || Width == 64 || Width == 128 || Width == 256,
            "Wasm64 {} has unsupported FPR source size {} bits", Operation, Width);
    return Width;
  }

  std::optional<uint32_t> VectorDestinationLocal(IR::Ref CodeNode, const char* Operation) {
    const IR::PhysicalRegister Destination {CodeNode};
    if (Destination.IsInvalid()) {
      Require(CodeNode->GetUses() == 0, "Wasm64 {} has an unallocated result with {} live uses", Operation, CodeNode->GetUses());
      return std::nullopt;
    }
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 {} result FPR {} is out of range", Operation, Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 {} fixed result FPR {} is out of range", Operation, Destination.Reg);
    } else {
      Require(false, "Wasm64 {} result must use an allocated or fixed FPR local", Operation);
    }
    return LocalForRegister(Destination);
  }

  uint32_t VectorDestinationHighLocal(IR::Ref CodeNode, const char* Operation) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed,
            "Wasm64 {} result must use an allocated or fixed FPR local", Operation);
    return HighLocalForRegister(Destination);
  }

  void EmitPaddedVectorValue(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Value,
                             uint32_t SourceWidth, const char* Operation) {
    if (SourceWidth >= 128) {
      EmitFPRValue(Function, IR, Value);
      return;
    }

    // Scalar FPR SSA values define only their declared low bits. Rebuild the
    // local as a zero-padded v128 before preserving untouched elements.
    Function.V128Const({});
    EmitFPRValue(Function, IR, Value);
    Require(Function.I64x2ExtractLane(0), "Wasm64 {} could not read the low FPR value", Operation);
    if (SourceWidth < 64) {
      const uint64_t Mask = (uint64_t {1} << SourceWidth) - 1;
      Function.I64Const(static_cast<int64_t>(Mask));
      Function.I64And();
    }
    Require(Function.I64x2ReplaceLane(0), "Wasm64 {} could not build a zero-padded FPR value", Operation);
  }

  IR::PhysicalRegister FPRPhysicalRegister(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, const char* Operation) {
    Require(!Value.IsInvalid(), "Wasm64 {} received an invalid FPR value", Operation);
    const IR::PhysicalRegister Register = Value.IsImmediate() ? IR::PhysicalRegister(Value) : IR::PhysicalRegister(IR.GetNode(Value));
    Require(Register.AsRegClass() == IR::RegClass::FPR || Register.AsRegClass() == IR::RegClass::FPRFixed,
            "Wasm64 {} value is not assigned to an FPR local", Operation);
    return Register;
  }

  void EmitSnapshotVectorValue(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Value,
                               uint32_t RegisterWidth, uint32_t SourceWidth, const char* Operation) {
    const uint32_t LowWidth = SourceWidth < 128 ? SourceWidth : 128;
    EmitPaddedVectorValue(Function, IR, Value, LowWidth, Operation);
    Function.LocalSet(WasmMemoryVectorLocal);

    if (RegisterWidth != 256) {
      return;
    }

    if (SourceWidth == 256) {
      Function.LocalGet(HighLocalForRegister(FPRPhysicalRegister(IR, Value, Operation)));
    } else {
      Function.V128Const({});
    }
    Function.LocalSet(WasmSystemVectorLocal);
  }

  void EmitReplaceLane(CodeEmitter::FunctionEmitter& Function, uint32_t Width, uint8_t Index, const char* Operation);

  void EmitLoadVectorElementIntoSnapshot(LoweringContext& Context, uint32_t ElementWidth, uint8_t Index, uint32_t RegisterWidth,
                                         uint32_t LoadedValueLocal, const char* Operation) {
    const uint32_t LanesPerHalf = 128 / ElementWidth;
    const bool HighHalf = RegisterWidth == 256 && Index >= LanesPerHalf;
    const uint8_t Lane = static_cast<uint8_t>(HighHalf ? Index - LanesPerHalf : Index);
    const uint32_t VectorLocal = HighHalf ? WasmSystemVectorLocal : WasmMemoryVectorLocal;

    Context.Function.LocalGet(VectorLocal);
    Context.Function.LocalGet(LoadedValueLocal);
    if (ElementWidth < 64) {
      Context.Function.I32WrapI64();
    }
    EmitReplaceLane(Context.Function, ElementWidth, Lane, Operation);
    Context.Function.LocalSet(VectorLocal);
  }

  void EmitExtractLane(CodeEmitter::FunctionEmitter& Function, uint32_t Width, uint8_t Index, const char* Operation) {
    switch (Width) {
    case 8: Require(Function.I8x16ExtractLaneU(Index), "Wasm64 {} could not extract byte lane {}", Operation, Index); return;
    case 16: Require(Function.I16x8ExtractLaneU(Index), "Wasm64 {} could not extract word lane {}", Operation, Index); return;
    case 32: Require(Function.I32x4ExtractLane(Index), "Wasm64 {} could not extract dword lane {}", Operation, Index); return;
    case 64: Require(Function.I64x2ExtractLane(Index), "Wasm64 {} could not extract qword lane {}", Operation, Index); return;
    default: Require(false, "Wasm64 {} has unsupported {}-bit elements", Operation, Width); return;
    }
  }

  void EmitReplaceLane(CodeEmitter::FunctionEmitter& Function, uint32_t Width, uint8_t Index, const char* Operation) {
    switch (Width) {
    case 8: Require(Function.I8x16ReplaceLane(Index), "Wasm64 {} could not replace byte lane {}", Operation, Index); return;
    case 16: Require(Function.I16x8ReplaceLane(Index), "Wasm64 {} could not replace word lane {}", Operation, Index); return;
    case 32: Require(Function.I32x4ReplaceLane(Index), "Wasm64 {} could not replace dword lane {}", Operation, Index); return;
    case 64: Require(Function.I64x2ReplaceLane(Index), "Wasm64 {} could not replace qword lane {}", Operation, Index); return;
    default: Require(false, "Wasm64 {} has unsupported {}-bit elements", Operation, Width); return;
    }
  }

  void EmitClearUpper64(CodeEmitter::FunctionEmitter& Function, const char* Operation) {
    Function.I64Const(0);
    Require(Function.I64x2ReplaceLane(1), "Wasm64 {} could not clear the upper half of a 64-bit result", Operation);
  }

} // namespace

void EmitVectorMemoryElement(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp != nullptr, "Wasm64 VectorMemoryElement received null IR op");
  const uint32_t RegisterWidth = RegisterBitWidth(IROp->Size, "VectorMemoryElement");
  const uint32_t ElementWidth = ElementBitWidth(IROp->ElementSize, "VectorMemoryElement");
  Require(RegisterWidth % ElementWidth == 0, "Wasm64 VectorMemoryElement element size does not divide the vector size");
  const uint32_t LaneCount = RegisterWidth / ElementWidth;
  const uint32_t ElementBytes = ElementWidth / 8;

  switch (IROp->Op) {
  case IR::IROps::OP_VLOADVECTORELEMENT:
  case IR::IROps::OP_WASMVLOADVECTORELEMENT:
  case IR::IROps::OP_WASMVLOADCONTEXTELEMENT: {
    IR::OrderedNodeWrapper DstSrc;
    IR::OrderedNodeWrapper Addr;
    IR::OrderedNodeWrapper ContextIndex;
    uint32_t ContextStride = 0;
    bool IsContextElementLoad = false;
    uint8_t Index;
    const char* Operation;
    if (IROp->Op == IR::IROps::OP_VLOADVECTORELEMENT) {
      const auto* Op = Context.IR.GetOp<IR::IROp_VLoadVectorElement>(CodeNode);
      Require(Op != nullptr, "Wasm64 VLoadVectorElement missing payload");
      DstSrc = Op->DstSrc;
      Addr = Op->Addr;
      Index = Op->Index;
      Operation = "VLoadVectorElement";
    } else if (IROp->Op == IR::IROps::OP_WASMVLOADVECTORELEMENT) {
      const auto* Op = Context.IR.GetOp<IR::IROp_WasmVLoadVectorElement>(CodeNode);
      Require(Op != nullptr, "Wasm64 WasmVLoadVectorElement missing payload");
      DstSrc = Op->DstSrc;
      Addr = Op->Addr;
      Index = Op->Index;
      Operation = "WasmVLoadVectorElement";
    } else {
      const auto* Op = Context.IR.GetOp<IR::IROp_WasmVLoadContextElement>(CodeNode);
      Require(Op != nullptr, "Wasm64 WasmVLoadContextElement missing payload");
      DstSrc = Op->DstSrc;
      Index = Op->Lane;
      ContextIndex = Op->ContextIndex;
      ContextStride = Op->Stride;
      IsContextElementLoad = true;
      Operation = "WasmVLoadContextElement";
    }
    const std::optional<uint32_t> DestinationLocal = VectorDestinationLocal(CodeNode, Operation);
    if (IsContextElementLoad) {
      if (Context.PendingCarryInvert) {
        Context.Function.LocalGet(WasmNZCVLocal);
        Context.Function.I32Const(1 << 29);
        Context.Function.I32Xor();
        Context.Function.LocalSet(WasmNZCVLocal);
        Context.PendingCarryInvert = false;
      }
      EmitMaterializeGuestRegisters(Context.Function, Context.UsedRegisters);
    }

    if (DestinationLocal) {
      const uint32_t SourceWidth = FPRValueBitWidth(Context.IR, DstSrc, RegisterWidth, Operation);
      Require(Index < LaneCount, "Wasm64 {} index {} exceeds {}-lane result", Operation, Index, LaneCount);

      // A narrow typed source may seed a wider result (notably x87's low 64-bit
      // prefix before the final 16-bit element is loaded into lane 4).
      EmitSnapshotVectorValue(Context.Function, Context.IR, DstSrc, RegisterWidth, SourceWidth, Operation);
      if (IsContextElementLoad) {
        EmitCheckedContextIndexedAddress(Context, ContextIndex, 0, ContextStride, ElementBytes);
        EmitContextLoad(Context.Function, 0, IROp->ElementSize);
        Context.Function.LocalSet(WasmMemoryResultLocal);
      } else {
        EmitValue(Context.Function, Context.IR, Addr, Context.GuestEntry);
        EmitGuestMemoryLoad(Context, IROp->ElementSize);
        Context.Function.LocalSet(WasmMemoryResultLocal);
      }
      EmitLoadVectorElementIntoSnapshot(Context, ElementWidth, Index, RegisterWidth, WasmMemoryResultLocal, Operation);
      Context.Function.LocalGet(WasmMemoryVectorLocal);
      if (IROp->Size == IR::OpSize::i64Bit) {
        EmitClearUpper64(Context.Function, Operation);
      }
      Context.Function.LocalSet(*DestinationLocal);
      if (RegisterWidth == 256) {
        Context.Function.LocalGet(WasmSystemVectorLocal);
        Context.Function.LocalSet(VectorDestinationHighLocal(CodeNode, Operation));
      }
      return;
    }

    Require(Index < LaneCount, "Wasm64 {} index {} exceeds {}-lane result", Operation, Index, LaneCount);
    if (IsContextElementLoad) {
      EmitCheckedContextIndexedAddress(Context, ContextIndex, 0, ContextStride, ElementBytes);
      EmitContextLoad(Context.Function, 0, IROp->ElementSize);
    } else {
      EmitValue(Context.Function, Context.IR, Addr, Context.GuestEntry);
      EmitGuestMemoryLoad(Context, IROp->ElementSize);
    }
    Context.Function.Drop();
    return;
  }
  case IR::IROps::OP_VSTOREVECTORELEMENT: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VStoreVectorElement>(CodeNode);
    Require(Op != nullptr, "Wasm64 VStoreVectorElement missing payload");
    const uint32_t SourceWidth = FPRValueBitWidth(Context.IR, Op->Value, RegisterWidth, "VStoreVectorElement");
    Require(Op->Index < LaneCount, "Wasm64 VStoreVectorElement index {} exceeds {}-lane source", Op->Index, LaneCount);
    Require((static_cast<uint32_t>(Op->Index) + 1) * ElementBytes <= SourceWidth / 8,
            "Wasm64 VStoreVectorElement lane {} exceeds its {}-bit source", Op->Index, SourceWidth);

    EmitValue(Context.Function, Context.IR, Op->Addr, Context.GuestEntry);
    const bool HighHalf = RegisterWidth == 256 && Op->Index >= 128 / ElementWidth;
    if (HighHalf) {
      Context.Function.LocalGet(HighLocalForRegister(FPRPhysicalRegister(Context.IR, Op->Value, "VStoreVectorElement")));
    } else {
      EmitFPRValue(Context.Function, Context.IR, Op->Value);
    }
    const uint8_t Lane = static_cast<uint8_t>(HighHalf ? Op->Index - 128 / ElementWidth : Op->Index);
    EmitExtractLane(Context.Function, ElementWidth, Lane, "VStoreVectorElement");
    if (ElementWidth < 64) {
      Context.Function.I64ExtendI32U();
    }
    EmitGuestMemoryStore(Context, IROp->ElementSize);
    return;
  }
  default: EmitUnsupported(IROp); return;
  }
}

} // namespace FEXCore::CPU::Wasm64
