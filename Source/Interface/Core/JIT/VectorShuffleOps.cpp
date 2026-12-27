// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <array>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  using ByteShuffle = std::array<uint8_t, 16>;

  constexpr ByteShuffle ZeroVector {};

  void EmitClearUpper64(CodeEmitter::FunctionEmitter& Function) {
    Function.I64Const(0);
    Require(Function.I64x2ReplaceLane(1), "Wasm64 could not clear the upper half of a 64-bit vector");
  }

  void Require128BitVector(IR::OpSize Size, const char* Operation) {
    Require(Size == IR::OpSize::i128Bit, "Wasm64 {} supports only 128-bit vectors", Operation);
  }

  uint32_t VectorShuffleDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination(CodeNode);
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 allocated FPR shuffle result {} is out of range", Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 fixed FPR shuffle result {} is out of range", Destination.Reg);
    } else {
      Require(false, "Wasm64 vector shuffle result must use an allocated or fixed FPR local");
    }
    return LocalForRegister(Destination);
  }

  uint32_t ElementBytes(IR::OpSize Size, const char* Operation) {
    const uint32_t Bytes = static_cast<uint8_t>(Size);
    Require(Bytes == 1 || Bytes == 2 || Bytes == 4 || Bytes == 8, "Wasm64 {} supports only 8/16/32/64-bit lanes (got {} bytes)", Operation, Bytes);
    return Bytes;
  }

  enum class LaneShuffleKind {
    ZipLower,
    ZipUpper,
    UnzipEven,
    UnzipOdd,
    TransposeEven,
    TransposeOdd,
  };

  ByteShuffle MakeLaneShuffle(uint32_t RegisterBytes, uint32_t LaneBytes, LaneShuffleKind Kind) {
    ByteShuffle Result {};
    const uint32_t LaneCount = RegisterBytes / LaneBytes;

    for (uint32_t OutputLane = 0; OutputLane < LaneCount; ++OutputLane) {
      uint32_t SourceLane;
      bool FromUpper;

      switch (Kind) {
      case LaneShuffleKind::ZipLower:
      case LaneShuffleKind::ZipUpper: {
        const uint32_t HalfLane = OutputLane / 2;
        const uint32_t InputLane = HalfLane + (Kind == LaneShuffleKind::ZipUpper ? LaneCount / 2 : 0);
        FromUpper = (OutputLane & 1) != 0;
        SourceLane = InputLane;
        break;
      }
      case LaneShuffleKind::UnzipEven:
      case LaneShuffleKind::UnzipOdd: {
        const uint32_t HalfLane = OutputLane % (LaneCount / 2);
        FromUpper = OutputLane >= LaneCount / 2;
        SourceLane = HalfLane * 2 + (Kind == LaneShuffleKind::UnzipOdd ? 1 : 0);
        break;
      }
      case LaneShuffleKind::TransposeEven:
      case LaneShuffleKind::TransposeOdd: {
        const uint32_t PairLane = OutputLane / 2;
        FromUpper = (OutputLane & 1) != 0;
        SourceLane = PairLane * 2 + (Kind == LaneShuffleKind::TransposeOdd ? 1 : 0);
        break;
      }
      }

      // The second Wasm source starts at selector 16 even when the guest
      // registers occupy only the low eight bytes of their v128 locals.
      const uint32_t SourceByte = SourceLane * LaneBytes + (FromUpper ? 16 : 0);
      const uint32_t OutputByte = OutputLane * LaneBytes;
      for (uint32_t Byte = 0; Byte < LaneBytes; ++Byte) {
        Result[OutputByte + Byte] = static_cast<uint8_t>(SourceByte + Byte);
      }
    }

    return Result;
  }

  ByteShuffle MakeReverseShuffle(uint32_t ElementByteCount, uint32_t GroupByteCount) {
    ByteShuffle Result {};
    const uint32_t ElementsPerGroup = GroupByteCount / ElementByteCount;

    for (uint32_t OutputByte = 0; OutputByte < Result.size(); ++OutputByte) {
      const uint32_t GroupBase = OutputByte / GroupByteCount * GroupByteCount;
      const uint32_t ByteInGroup = OutputByte % GroupByteCount;
      const uint32_t OutputElement = ByteInGroup / ElementByteCount;
      const uint32_t ByteInElement = ByteInGroup % ElementByteCount;
      const uint32_t InputElement = ElementsPerGroup - 1 - OutputElement;
      Result[OutputByte] = static_cast<uint8_t>(GroupBase + InputElement * ElementByteCount + ByteInElement);
    }

    return Result;
  }

  void EmitShuffle(LoweringContext& Context, IR::Ref CodeNode, IR::OrderedNodeWrapper First, IR::OrderedNodeWrapper Second,
                   const ByteShuffle& Lanes, IR::OpSize Size) {
    auto& Function = Context.Function;
    const bool IsMMX = Size == IR::OpSize::i64Bit;
    if (IsMMX) {
      EmitFPRValue(Function, Context.IR, First);
      EmitFPRValue(Function, Context.IR, Second);
    } else {
      EmitVectorValue(Function, Context.IR, First, Context.GuestEntry);
      EmitVectorValue(Function, Context.IR, Second, Context.GuestEntry);
    }
    Require(Function.I8x16Shuffle(Lanes), "Wasm64 generated an invalid i8x16.shuffle selector");
    if (IsMMX) {
      EmitClearUpper64(Function);
    }
    Function.LocalSet(VectorShuffleDestinationLocal(CodeNode));
  }

  template<typename OpType>
  void EmitBinaryLaneShuffle(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, LaneShuffleKind Kind, const char* Operation) {
    const auto Size = IROp->Size;
    Require(Size == IR::OpSize::i64Bit || Size == IR::OpSize::i128Bit, "Wasm64 {} supports only 64/128-bit vectors", Operation);
    const uint32_t RegisterBytes = static_cast<uint8_t>(Size);
    const uint32_t LaneBytes = ElementBytes(IROp->ElementSize, Operation);
    Require(LaneBytes < RegisterBytes, "Wasm64 {} requires at least two lanes (vector={} bytes, lane={} bytes)", Operation,
            RegisterBytes, LaneBytes);
    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);
    EmitShuffle(Context, CodeNode, Op->VectorLower, Op->VectorUpper, MakeLaneShuffle(RegisterBytes, LaneBytes, Kind), Size);
  }

  template<typename OpType>
  void EmitVectorReverse(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, uint32_t GroupBytes, const char* Operation) {
    Require(IROp->Size == IR::OpSize::i64Bit || IROp->Size == IR::OpSize::i128Bit, "Wasm64 {} supports only 64/128-bit vectors", Operation);
    const uint32_t LaneBytes = ElementBytes(IROp->ElementSize, Operation);
    Require(LaneBytes < GroupBytes && GroupBytes % LaneBytes == 0, "Wasm64 {} does not support {}-byte lanes", Operation, LaneBytes);
    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);
    const auto Lanes = MakeReverseShuffle(LaneBytes, GroupBytes);
    EmitShuffle(Context, CodeNode, Op->Vector, Op->Vector, Lanes, IROp->Size);
  }

  void EmitVectorExtractLow64(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
    const uint32_t LaneBytes = ElementBytes(IROp->ElementSize, "VExtr");
    Require(LaneBytes <= 8, "Wasm64 64-bit VExtr lane exceeds 64 bits");
    const auto* Op = Context.IR.GetOp<IR::IROp_VExtr>(CodeNode);
    constexpr uint32_t Width = 8;
    auto& Function = Context.Function;
    const uint32_t Start = static_cast<uint32_t>(Op->Index) * LaneBytes;
    if (Start >= 2 * Width) {
      Function.V128Const(ZeroVector);
    } else if (Start == 0) {
      EmitFPRValue(Function, Context.IR, Op->VectorUpper);
      EmitClearUpper64(Function);
    } else if (Start == Width) {
      EmitFPRValue(Function, Context.IR, Op->VectorLower);
      EmitClearUpper64(Function);
    } else if (Start < Width) {
      // The two MMX operands occupy separate v128 locals. Select only their
      // low qwords, with VectorUpper first as in the 128-bit VExtr path.
      ByteShuffle Lanes {};
      for (uint32_t Byte = 0; Byte < Width; ++Byte) {
        const uint32_t Index = Start + Byte;
        Lanes[Byte] = static_cast<uint8_t>(Index < Width ? Index : 16 + Index - Width);
      }
      EmitFPRValue(Function, Context.IR, Op->VectorUpper);
      EmitFPRValue(Function, Context.IR, Op->VectorLower);
      Require(Function.I8x16Shuffle(Lanes), "Wasm64 generated an invalid 64-bit VExtr shuffle selector");
      EmitClearUpper64(Function);
    } else {
      ByteShuffle Lanes;
      Lanes.fill(16);
      for (uint32_t Byte = 0; Byte < 2 * Width - Start; ++Byte) {
        Lanes[Byte] = static_cast<uint8_t>(Start - Width + Byte);
      }
      EmitFPRValue(Function, Context.IR, Op->VectorLower);
      Function.V128Const(ZeroVector);
      Require(Function.I8x16Shuffle(Lanes), "Wasm64 generated an invalid 64-bit VExtr tail selector");
    }
    Function.LocalSet(VectorShuffleDestinationLocal(CodeNode));
  }

  void EmitVectorExtract(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
    if (IROp->Size == IR::OpSize::i64Bit) {
      EmitVectorExtractLow64(Context, CodeNode, IROp);
      return;
    }
    Require128BitVector(IROp->Size, "VExtr");
    const uint32_t LaneBytes = ElementBytes(IROp->ElementSize, "VExtr");
    const auto* Op = Context.IR.GetOp<IR::IROp_VExtr>(CodeNode);
    const uint32_t LaneCount = 16 / LaneBytes;
    const uint32_t StartByte = static_cast<uint32_t>(Op->Index) * LaneBytes;

    // Native EXT accepts an in-register lane index for wider elements. Byte extracts also cover
    // the second source register, as used by PALIGNR, and zero the tail after that register.
    Require(LaneBytes == 1 || Op->Index < LaneCount, "Wasm64 VExtr only supports in-register indices for {}-byte lanes (got {})", LaneBytes,
            Op->Index);
    if (StartByte >= 32) {
      Context.Function.V128Const(ZeroVector);
    } else if (StartByte == 0) {
      EmitVectorValue(Context.Function, Context.IR, Op->VectorUpper, Context.GuestEntry);
    } else if (StartByte == 16) {
      EmitVectorValue(Context.Function, Context.IR, Op->VectorLower, Context.GuestEntry);
    } else if (StartByte < 16) {
      ByteShuffle Lanes {};
      for (uint32_t Byte = 0; Byte < Lanes.size(); ++Byte) {
        Lanes[Byte] = static_cast<uint8_t>(StartByte + Byte);
      }
      // The native EXT operand order and FEX IR semantics place VectorUpper first in lane order.
      EmitVectorValue(Context.Function, Context.IR, Op->VectorUpper, Context.GuestEntry);
      EmitVectorValue(Context.Function, Context.IR, Op->VectorLower, Context.GuestEntry);
      Require(Context.Function.I8x16Shuffle(Lanes), "Wasm64 generated an invalid VExtr shuffle selector");
    } else {
      const uint32_t StartInLower = StartByte - 16;
      ByteShuffle Lanes {};
      for (uint32_t Byte = 0; Byte < Lanes.size(); ++Byte) {
        const uint32_t SourceByte = StartInLower + Byte;
        Lanes[Byte] = SourceByte < 16 ? static_cast<uint8_t>(SourceByte) : 16;
      }
      EmitVectorValue(Context.Function, Context.IR, Op->VectorLower, Context.GuestEntry);
      Context.Function.V128Const(ZeroVector);
      Require(Context.Function.I8x16Shuffle(Lanes), "Wasm64 generated an invalid VExtr tail selector");
    }

    Context.Function.LocalSet(VectorShuffleDestinationLocal(CodeNode));
  }

  void EmitPShufB(LoweringContext& Context, IR::Ref CodeNode, IR::OpSize Size) {
    const bool IsMMX = Size == IR::OpSize::i64Bit;
    Require(IsMMX || Size == IR::OpSize::i128Bit, "Wasm64 PSHUFB supports only 64/128-bit vectors");
    const auto* Op = Context.IR.GetOp<IR::IROp_WasmVPShufB>(CodeNode);
    auto& Function = Context.Function;
    ByteShuffle IndexMask;
    IndexMask.fill(IsMMX ? 0x87 : 0x8f);

    // Bit 7 makes the swizzle index out of bounds, yielding zero. All
    // other retained bits select within the original MMX or XMM operand.
    EmitFPRValue(Function, Context.IR, Op->VectorTable);
    EmitFPRValue(Function, Context.IR, Op->VectorIndices);
    Function.V128Const(IndexMask);
    Function.V128And();
    Function.I8x16Swizzle();
    if (IsMMX) {
      EmitClearUpper64(Function);
    }
    Function.LocalSet(VectorShuffleDestinationLocal(CodeNode));
  }

  void EmitVectorTableLookup1(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
    const bool Is64Bit = IROp->Size == IR::OpSize::i64Bit;
    Require(Is64Bit || IROp->Size == IR::OpSize::i128Bit, "Wasm64 VTBL1 supports only 64/128-bit vectors");
    const auto* Op = Context.IR.GetOp<IR::IROp_VTBL1>(CodeNode);

    const auto EmitOperand = [&](IR::OrderedNodeWrapper Value, const char* Name) {
      if (!Is64Bit) {
        EmitVectorValue(Context.Function, Context.IR, Value, Context.GuestEntry);
        return;
      }

      Require(!Value.IsInvalid(), "Wasm64 VTBL1 received an invalid {} operand", Name);
      if (!Value.IsImmediate()) {
        const auto SourceSize = Context.IR.GetOp<IR::IROp_Header>(Value)->Size;
        Require(SourceSize == IR::OpSize::i64Bit || SourceSize == IR::OpSize::i128Bit,
                "Wasm64 64-bit VTBL1 {} source must be 64/128 bits (got {})", Name, static_cast<uint8_t>(SourceSize));
      }

      // MMX PSHUFB has only eight table/index bytes. FPR locals are v128, so clear the
      // stale upper half before swizzle: indices 8..15 must see zero table bytes.
      EmitFPRValue(Context.Function, Context.IR, Value);
      EmitClearUpper64(Context.Function);
    };

    EmitOperand(Op->VectorTable, "table");
    EmitOperand(Op->VectorIndices, "indices");
    Context.Function.I8x16Swizzle();
    if (Is64Bit) {
      EmitClearUpper64(Context.Function);
    }
    Context.Function.LocalSet(VectorShuffleDestinationLocal(CodeNode));
  }

  void EmitVectorTableLookup2(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
    Require128BitVector(IROp->Size, "VTBL2");
    const auto* Op = Context.IR.GetOp<IR::IROp_VTBL2>(CodeNode);
    std::array<uint8_t, 16> Sixteen {};
    Sixteen.fill(16);

    EmitVectorValue(Context.Function, Context.IR, Op->VectorTable1, Context.GuestEntry);
    EmitVectorValue(Context.Function, Context.IR, Op->VectorIndices, Context.GuestEntry);
    Context.Function.I8x16Swizzle();

    EmitVectorValue(Context.Function, Context.IR, Op->VectorTable2, Context.GuestEntry);
    EmitVectorValue(Context.Function, Context.IR, Op->VectorIndices, Context.GuestEntry);
    Context.Function.V128Const(Sixteen);
    Context.Function.I8x16Sub();
    Context.Function.I8x16Swizzle();
    Context.Function.V128Or();
    Context.Function.LocalSet(VectorShuffleDestinationLocal(CodeNode));
  }

  void EmitVectorTableLookupExtend1(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
    Require128BitVector(IROp->Size, "VTBX1");
    const auto* Op = Context.IR.GetOp<IR::IROp_VTBX1>(CodeNode);
    std::array<uint8_t, 16> HighNibble {};
    HighNibble.fill(0xF0);

    EmitVectorValue(Context.Function, Context.IR, Op->VectorTable, Context.GuestEntry);
    EmitVectorValue(Context.Function, Context.IR, Op->VectorIndices, Context.GuestEntry);
    Context.Function.I8x16Swizzle();

    EmitVectorValue(Context.Function, Context.IR, Op->VectorSrcDst, Context.GuestEntry);
    EmitVectorValue(Context.Function, Context.IR, Op->VectorIndices, Context.GuestEntry);
    Context.Function.V128Const(HighNibble);
    Context.Function.V128And();
    Context.Function.V128Const(ZeroVector);
    Context.Function.I8x16Eq();
    Context.Function.V128Bitselect();
    Context.Function.LocalSet(VectorShuffleDestinationLocal(CodeNode));
  }
} // namespace

void EmitVectorShuffle(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VZIP: EmitBinaryLaneShuffle<IR::IROp_VZip>(Context, CodeNode, IROp, LaneShuffleKind::ZipLower, "VZip"); return;
  case IR::IROps::OP_VZIP2: EmitBinaryLaneShuffle<IR::IROp_VZip2>(Context, CodeNode, IROp, LaneShuffleKind::ZipUpper, "VZip2"); return;
  case IR::IROps::OP_VUNZIP: EmitBinaryLaneShuffle<IR::IROp_VUnZip>(Context, CodeNode, IROp, LaneShuffleKind::UnzipEven, "VUnZip"); return;
  case IR::IROps::OP_VUNZIP2:
    EmitBinaryLaneShuffle<IR::IROp_VUnZip2>(Context, CodeNode, IROp, LaneShuffleKind::UnzipOdd, "VUnZip2");
    return;
  case IR::IROps::OP_VTRN: EmitBinaryLaneShuffle<IR::IROp_VTrn>(Context, CodeNode, IROp, LaneShuffleKind::TransposeEven, "VTrn"); return;
  case IR::IROps::OP_VTRN2: EmitBinaryLaneShuffle<IR::IROp_VTrn2>(Context, CodeNode, IROp, LaneShuffleKind::TransposeOdd, "VTrn2"); return;
  case IR::IROps::OP_VREV32: EmitVectorReverse<IR::IROp_VRev32>(Context, CodeNode, IROp, 4, "VRev32"); return;
  case IR::IROps::OP_VREV64: EmitVectorReverse<IR::IROp_VRev64>(Context, CodeNode, IROp, 8, "VRev64"); return;
  case IR::IROps::OP_VEXTR: EmitVectorExtract(Context, CodeNode, IROp); return;
  case IR::IROps::OP_WASMVPSHUFB: EmitPShufB(Context, CodeNode, IROp->Size); return;
  case IR::IROps::OP_VTBL1: EmitVectorTableLookup1(Context, CodeNode, IROp); return;
  case IR::IROps::OP_VTBL2: EmitVectorTableLookup2(Context, CodeNode, IROp); return;
  case IR::IROps::OP_VTBX1: EmitVectorTableLookupExtend1(Context, CodeNode, IROp); return;
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
