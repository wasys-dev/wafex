// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "VectorState.h"

#include <array>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  uint32_t ElementBitWidth(IR::OpSize Size, const char* Operation) {
    const uint32_t Width = IR::OpSizeAsBits(Size);
    Require(Width == 8 || Width == 16 || Width == 32 || Width == 64,
            "Wasm64 {} supports only 8/16/32/64-bit elements", Operation);
    return Width;
  }

  uint32_t VectorValueBitWidth(IR::OpSize Size, const char* Operation) {
    const uint32_t Width = IR::OpSizeAsBits(Size);
    Require(Width == 32 || Width == 64 || Width == 128 || Width == 256,
            "Wasm64 {} supports only 32/64/128/256-bit source vectors (got {} bits)", Operation, Width);
    return Width;
  }

  uint32_t VectorRegisterBitWidth(IR::OpSize Size, const char* Operation) {
    const uint32_t Width = IR::OpSizeAsBits(Size);
    Require(Width == 64 || Width == 128 || Width == 256,
            "Wasm64 {} supports only 64/128/256-bit vectors (got {} bits)", Operation, Width);
    return Width;
  }

  uint32_t VectorSourceBitWidth(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, uint32_t PhysicalWidth,
                                const char* Operation) {
    Require(!Value.IsInvalid(), "Wasm64 {} received an invalid vector source", Operation);
    if (Value.IsImmediate()) {
      // A physical register reference carries no typed value size. For ops
      // which preserve a RegisterSize field, the caller passes that actual
      // register width here. VExtractToGPR does not retain it in the header,
      // so that operation instead uses its vector operand's typed ValueSize;
      // fixed XMM references remain 128-bit there.
      return PhysicalWidth;
    }

    const uint32_t Width = IR::OpSizeAsBits(IR.GetOp<IR::IROp_Header>(Value)->Size);
    Require(Width == 32 || Width == 64 || Width == 128 || Width == 256,
            "Wasm64 {} source must be a 32/64/128/256-bit FPR value (got {} bits)", Operation, Width);
    return Width;
  }

  uint32_t VectorDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination(CodeNode);
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed,
            "Wasm64 vector transfer result must use an allocated or fixed FPR local");
    return LocalForRegister(Destination);
  }

  uint32_t VectorDestinationHighLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination(CodeNode);
    Require(Destination.AsRegClass() == IR::RegClass::FPR,
            "Wasm64 256-bit vector transfer result requires an allocated FPR pair");
    return HighLocalForRegister(Destination);
  }

  IR::PhysicalRegister VectorSourceRegister(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, const char* Operation) {
    Require(!Value.IsInvalid(), "Wasm64 {} received an invalid vector source", Operation);
    const IR::PhysicalRegister Register = Value.IsImmediate() ? IR::PhysicalRegister(Value) : IR::PhysicalRegister(IR.GetNode(Value));
    Require(Register.AsRegClass() == IR::RegClass::FPR || Register.AsRegClass() == IR::RegClass::FPRFixed,
            "Wasm64 {} source must use an allocated or fixed FPR local", Operation);
    return Register;
  }

  void EmitVectorHalf(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Value,
                      uint32_t SourceWidth, uint32_t Half, const char* Operation) {
    Require(Half < 2, "Wasm64 {} requested invalid 256-bit vector half {}", Operation, Half);
    if (Half == 1 && SourceWidth < 256) {
      Function.V128Const(std::array<uint8_t, 16> {});
      return;
    }

    const IR::PhysicalRegister Register = VectorSourceRegister(IR, Value, Operation);
    Require(Half == 0 || Register.AsRegClass() == IR::RegClass::FPR,
            "Wasm64 {} cannot read a 256-bit high half from a fixed FPR", Operation);
    Function.LocalGet(Half == 0 ? LocalForRegister(Register) : HighLocalForRegister(Register));
  }

  uint32_t VectorHalfLocal(IR::OrderedNodeWrapper Value, uint32_t Half, const IR::IRListView& IR, const char* Operation) {
    const IR::PhysicalRegister Register = VectorSourceRegister(IR, Value, Operation);
    Require(Half == 0 || Register.AsRegClass() == IR::RegClass::FPR,
            "Wasm64 {} cannot read a 256-bit high half from a fixed FPR", Operation);
    return Half == 0 ? LocalForRegister(Register) : HighLocalForRegister(Register);
  }

  uint32_t GPRDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination(CodeNode);
    Require(Destination.AsRegClass() == IR::RegClass::GPR || Destination.AsRegClass() == IR::RegClass::GPRFixed,
            "Wasm64 vector extraction result must use an allocated or fixed GPR local");
    return LocalForRegister(Destination);
  }

  void EmitExtractLane(CodeEmitter::FunctionEmitter& Function, uint32_t Width, uint8_t Index) {
    switch (Width) {
    case 8: Require(Function.I8x16ExtractLaneU(Index), "Wasm64 could not encode i8x16.extract_lane_u"); return;
    case 16: Require(Function.I16x8ExtractLaneU(Index), "Wasm64 could not encode i16x8.extract_lane_u"); return;
    case 32: Require(Function.I32x4ExtractLane(Index), "Wasm64 could not encode i32x4.extract_lane"); return;
    case 64: Require(Function.I64x2ExtractLane(Index), "Wasm64 could not encode i64x2.extract_lane"); return;
    default: Require(false, "Wasm64 vector transfer has unsupported {}-bit lane", Width); return;
    }
  }

  void EmitReplaceLane(CodeEmitter::FunctionEmitter& Function, uint32_t Width, uint8_t Index) {
    switch (Width) {
    case 8: Require(Function.I8x16ReplaceLane(Index), "Wasm64 could not encode i8x16.replace_lane"); return;
    case 16: Require(Function.I16x8ReplaceLane(Index), "Wasm64 could not encode i16x8.replace_lane"); return;
    case 32: Require(Function.I32x4ReplaceLane(Index), "Wasm64 could not encode i32x4.replace_lane"); return;
    case 64: Require(Function.I64x2ReplaceLane(Index), "Wasm64 could not encode i64x2.replace_lane"); return;
    default: Require(false, "Wasm64 vector transfer has unsupported {}-bit lane", Width); return;
    }
  }

  void EmitSplat(CodeEmitter::FunctionEmitter& Function, uint32_t Width) {
    switch (Width) {
    case 8: Function.I8x16Splat(); return;
    case 16: Function.I16x8Splat(); return;
    case 32: Function.I32x4Splat(); return;
    case 64: Function.I64x2Splat(); return;
    default: Require(false, "Wasm64 vector transfer has unsupported {}-bit lane", Width); return;
    }
  }

  void EmitClearVectorUpper64(CodeEmitter::FunctionEmitter& Function) {
    Function.I64Const(0);
    Require(Function.I64x2ReplaceLane(1), "Wasm64 could not clear the upper half of a 64-bit vector result");
  }

  void EmitMaskLow32(CodeEmitter::FunctionEmitter& Function) {
    Function.V128Const(std::array<uint8_t, 16> {0xff, 0xff, 0xff, 0xff});
    Function.V128And();
  }

  void EmitMaskLow64(CodeEmitter::FunctionEmitter& Function) {
    Function.V128Const(std::array<uint8_t, 16> {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff});
    Function.V128And();
  }

  void EmitGPRLaneValue(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Value,
                        uint32_t Width, uint64_t GuestEntry) {
    EmitValue(Function, IR, Value, GuestEntry);
    if (Width < 64) {
      // All narrow Wasm SIMD lane operations consume i32, while the JIT keeps
      // GPR values in i64 locals. The lane operation itself truncates to its
      // declared element width.
      Function.I32WrapI64();
    }
  }

  void EmitVectorExtractToGPR(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::Ref CodeNode,
                              const IR::IROp_Header* IROp, IR::OrderedNodeWrapper Vector, uint32_t SourceWidth,
                              uint8_t Index) {
    const uint32_t Width = ElementBitWidth(IROp->ElementSize, "VExtractToGPR");
    Require(IROp->Size == IROp->ElementSize, "Wasm64 VExtractToGPR result size must match its element size");
    Require(SourceWidth == 32 || SourceWidth == 64 || SourceWidth == 128 || SourceWidth == 256,
            "Wasm64 VExtractToGPR has unsupported {}-bit source", SourceWidth);
    Require(Width <= SourceWidth, "Wasm64 VExtractToGPR element is wider than its source vector");
    Require(!Vector.IsImmediate() || SourceWidth != 256 ||
              VectorSourceRegister(IR, Vector, "VExtractToGPR").AsRegClass() == IR::RegClass::FPR,
            "Wasm64 VExtractToGPR cannot read a 256-bit high half from a fixed FPR");

    const uint32_t LanesPerHalf = 128 / Width;
    Require(Index < SourceWidth / Width, "Wasm64 VExtractToGPR lane {} exceeds {}-bit source with {}-bit elements", Index,
            SourceWidth, Width);
    if (SourceWidth == 256) {
      const uint32_t Half = Index / LanesPerHalf;
      const uint8_t Lane = static_cast<uint8_t>(Index % LanesPerHalf);
      EmitVectorHalf(Function, IR, Vector, SourceWidth, Half, "VExtractToGPR");
      EmitExtractLane(Function, Width, Lane);
    } else {
      EmitVectorHalf(Function, IR, Vector, SourceWidth, 0, "VExtractToGPR");
      EmitExtractLane(Function, Width, Index);
    }
    if (Width < 64) {
      Function.I64ExtendI32U();
    }
    Function.LocalSet(GPRDestinationLocal(CodeNode));
  }
} // namespace

void LoweringContext::Op_VectorTransfer(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VEXTRACTTOGPR: {
    const auto* Op = IR.GetOp<IR::IROp_VExtractToGPR>(CodeNode);
    // The schema's first RegisterSize parameter is not stored in this op's
    // Header: Header.Size is the scalar destination ElementSize. The source
    // SSA value retains its own ValueSize and is the only safe width source.
    const uint32_t SourceWidth = VectorSourceBitWidth(IR, Op->Vector, 128, "VExtractToGPR");
    EmitVectorExtractToGPR(Function, IR, CodeNode, IROp, Op->Vector, SourceWidth, Op->Index);
    return;
  }
  case IR::IROps::OP_WASMVEXTRACTTOGPR: {
    const auto* Op = IR.GetOp<IR::IROp_WasmVExtractToGPR>(CodeNode);
    const uint32_t SourceWidth = VectorValueBitWidth(Op->VectorSize, "WasmVExtractToGPR");
    EmitVectorExtractToGPR(Function, IR, CodeNode, IROp, Op->Vector, SourceWidth, Op->Index);
    return;
  }
  case IR::IROps::OP_VCASTFROMGPR: {
    const auto* Op = IR.GetOp<IR::IROp_VCastFromGPR>(CodeNode);
    const uint32_t RegisterWidth = VectorRegisterBitWidth(IROp->Size, "VCastFromGPR");
    const uint32_t Width = ElementBitWidth(IROp->ElementSize, "VCastFromGPR");
    Require(Width <= RegisterWidth, "Wasm64 VCastFromGPR {}-bit element exceeds the {}-bit destination", Width, RegisterWidth);

    // Cast copies only the low element bits and clears all remaining vector
    // bits. Start with zero and replace lane zero with the wrapped GPR value.
    Function.V128Const({});
    EmitGPRLaneValue(Function, IR, Op->Src, Width, GuestEntry);
    EmitReplaceLane(Function, Width, 0);
    Function.LocalSet(VectorDestinationLocal(CodeNode));
    if (RegisterWidth == 256) {
      Function.V128Const(std::array<uint8_t, 16> {});
      Function.LocalSet(VectorDestinationHighLocal(CodeNode));
    }
    return;
  }
  case IR::IROps::OP_VDUPFROMGPR: {
    const auto* Op = IR.GetOp<IR::IROp_VDupFromGPR>(CodeNode);
    const uint32_t RegisterWidth = VectorRegisterBitWidth(IROp->Size, "VDupFromGPR");
    Require(RegisterWidth == 128 || RegisterWidth == 256, "Wasm64 VDupFromGPR supports only 128/256-bit vectors");
    const uint32_t Width = ElementBitWidth(IROp->ElementSize, "VDupFromGPR");

    EmitGPRLaneValue(Function, IR, Op->Src, Width, GuestEntry);
    EmitSplat(Function, Width);
    Function.LocalSet(VectorDestinationLocal(CodeNode));
    if (RegisterWidth == 256) {
      Function.LocalGet(VectorDestinationLocal(CodeNode));
      Function.LocalSet(VectorDestinationHighLocal(CodeNode));
    }
    return;
  }
  case IR::IROps::OP_VINSGPR: {
    const auto* Op = IR.GetOp<IR::IROp_VInsGPR>(CodeNode);
    const uint32_t RegisterWidth = VectorRegisterBitWidth(IROp->Size, "VInsGPR");
    const uint32_t Width = ElementBitWidth(IROp->ElementSize, "VInsGPR");
    Require(Op->DestIdx < RegisterWidth / Width, "Wasm64 VInsGPR lane index {} exceeds {}-lane vector", Op->DestIdx,
            RegisterWidth / Width);

    if (RegisterWidth == 256) {
      const uint32_t SourceWidth = VectorSourceBitWidth(IR, Op->DestVector, RegisterWidth, "VInsGPR destination");
      Require(SourceWidth == RegisterWidth, "Wasm64 VInsGPR destination must provide all {} bits", RegisterWidth);
      EmitVectorHalf(Function, IR, Op->DestVector, SourceWidth, 0, "VInsGPR");
      Function.LocalSet(WasmMemoryVectorLocal);
      EmitVectorHalf(Function, IR, Op->DestVector, SourceWidth, 1, "VInsGPR");
      Function.LocalSet(WasmSystemVectorLocal);

      const uint32_t LanesPerHalf = 128 / Width;
      const bool HighHalf = Op->DestIdx >= LanesPerHalf;
      const uint8_t Lane = static_cast<uint8_t>(HighHalf ? Op->DestIdx - LanesPerHalf : Op->DestIdx);
      const uint32_t VectorLocal = HighHalf ? WasmSystemVectorLocal : WasmMemoryVectorLocal;
      Function.LocalGet(VectorLocal);
      EmitGPRLaneValue(Function, IR, Op->Src, Width, GuestEntry);
      EmitReplaceLane(Function, Width, Lane);
      Function.LocalSet(VectorLocal);

      Function.LocalGet(WasmMemoryVectorLocal);
      Function.LocalSet(VectorDestinationLocal(CodeNode));
      Function.LocalGet(WasmSystemVectorLocal);
      Function.LocalSet(VectorDestinationHighLocal(CodeNode));
      return;
    }
    Require(RegisterWidth == 128, "Wasm64 VInsGPR currently supports 128-bit vectors outside the paired i256 path");

    // Push the original vector before reading the scalar. If destination and
    // input alias the same IR local, the value is already safely on stack.
    EmitVectorValue(Function, IR, Op->DestVector, GuestEntry);
    EmitGPRLaneValue(Function, IR, Op->Src, Width, GuestEntry);
    EmitReplaceLane(Function, Width, Op->DestIdx);
    Function.LocalSet(VectorDestinationLocal(CodeNode));
    return;
  }
  case IR::IROps::OP_VINSELEMENT: {
    const auto* Op = IR.GetOp<IR::IROp_VInsElement>(CodeNode);
    const uint32_t RegisterWidth = VectorRegisterBitWidth(IROp->Size, "VInsElement");
    const uint32_t Width = ElementBitWidth(IROp->ElementSize, "VInsElement");

    const uint32_t DestSourceWidth = VectorSourceBitWidth(IR, Op->DestVector, RegisterWidth, "VInsElement destination");
    const uint32_t SourceWidth = VectorSourceBitWidth(IR, Op->SrcVector, RegisterWidth, "VInsElement source");
    Require(Op->DestIdx < RegisterWidth / Width,
            "Wasm64 VInsElement destination lane {} exceeds {}-bit result with {}-bit elements", Op->DestIdx, RegisterWidth, Width);
    Require(Op->SrcIdx < SourceWidth / Width,
            "Wasm64 VInsElement source lane {} exceeds {}-bit source with {}-bit elements", Op->SrcIdx, SourceWidth, Width);

    if (RegisterWidth == 256) {
      Require(DestSourceWidth == RegisterWidth,
              "Wasm64 VInsElement destination must provide all {} bits to preserve unmodified lanes", RegisterWidth);
      EmitVectorHalf(Function, IR, Op->DestVector, DestSourceWidth, 0, "VInsElement destination");
      Function.LocalSet(WasmMemoryVectorLocal);
      EmitVectorHalf(Function, IR, Op->DestVector, DestSourceWidth, 1, "VInsElement destination");
      Function.LocalSet(WasmSystemVectorLocal);

      const uint32_t LanesPerHalf = 128 / Width;
      const uint32_t SourceHalf = Op->SrcIdx / LanesPerHalf;
      const uint8_t SourceLane = static_cast<uint8_t>(Op->SrcIdx % LanesPerHalf);
      const bool DestHighHalf = Op->DestIdx >= LanesPerHalf;
      const uint8_t DestLane = static_cast<uint8_t>(DestHighHalf ? Op->DestIdx - LanesPerHalf : Op->DestIdx);
      const uint32_t DestLocal = DestHighHalf ? WasmSystemVectorLocal : WasmMemoryVectorLocal;
      const uint32_t SourceLocal = VectorHalfLocal(Op->SrcVector, SourceHalf, IR, "VInsElement source");

      Function.LocalGet(DestLocal);
      Function.LocalGet(SourceLocal);
      EmitExtractLane(Function, Width, SourceLane);
      EmitReplaceLane(Function, Width, DestLane);
      Function.LocalSet(DestLocal);

      Function.LocalGet(WasmMemoryVectorLocal);
      Function.LocalSet(VectorDestinationLocal(CodeNode));
      Function.LocalGet(WasmSystemVectorLocal);
      Function.LocalSet(VectorDestinationHighLocal(CodeNode));
      return;
    }

    // Leave the destination below the source on the operand stack. Extracting
    // the source lane then replacing the destination lane preserves all other
    // bits, including when both operands refer to the same vector local.
    if (IROp->Size == IR::OpSize::i64Bit) {
      const uint32_t DestinationSourceWidth = DestSourceWidth;
      EmitFPRValue(Function, IR, Op->DestVector);
      // A typed narrow destination contributes only its declared low bits;
      // discard stale local bytes, and restrict the result to the low 64 bits.
      if (DestinationSourceWidth == 32) {
        EmitMaskLow32(Function);
      } else {
        EmitMaskLow64(Function);
      }
      EmitFPRValue(Function, IR, Op->SrcVector);
    } else {
      // Keep the existing 128-bit contract: both vector operands must provide
      // a full vector, and all non-inserted destination bits are preserved.
      EmitVectorValue(Function, IR, Op->DestVector, GuestEntry);
      EmitVectorValue(Function, IR, Op->SrcVector, GuestEntry);
    }
    EmitExtractLane(Function, Width, Op->SrcIdx);
    EmitReplaceLane(Function, Width, Op->DestIdx);
    if (IROp->Size == IR::OpSize::i64Bit) {
      EmitClearVectorUpper64(Function);
    }
    Function.LocalSet(VectorDestinationLocal(CodeNode));
    return;
  }
  case IR::IROps::OP_VDUPELEMENT: {
    const auto* Op = IR.GetOp<IR::IROp_VDupElement>(CodeNode);
    const uint32_t RegisterWidth = VectorRegisterBitWidth(IROp->Size, "VDupElement");
    const uint32_t Width = ElementBitWidth(IROp->ElementSize, "VDupElement");
    const uint32_t SourceWidth = VectorSourceBitWidth(IR, Op->Vector, RegisterWidth, "VDupElement");
    Require(SourceWidth >= Width && Op->Index < SourceWidth / Width,
            "Wasm64 VDupElement lane index {} exceeds {}-bit source with {}-bit elements", Op->Index, SourceWidth, Width);

    if (RegisterWidth == 256) {
      const uint32_t LanesPerHalf = 128 / Width;
      const uint32_t Half = Op->Index / LanesPerHalf;
      const uint8_t Lane = static_cast<uint8_t>(Op->Index % LanesPerHalf);
      EmitVectorHalf(Function, IR, Op->Vector, SourceWidth, Half, "VDupElement");
      EmitExtractLane(Function, Width, Lane);
      EmitSplat(Function, Width);
      Function.LocalSet(VectorDestinationLocal(CodeNode));
      Function.LocalGet(VectorDestinationLocal(CodeNode));
      Function.LocalSet(VectorDestinationHighLocal(CodeNode));
      return;
    }

    // Narrow scalar FPR values occupy only their declared low bits. EmitFPRValue
    // preserves that typed value; validate above before extracting its lane.
    EmitFPRValue(Function, IR, Op->Vector);
    EmitExtractLane(Function, Width, Op->Index);
    EmitSplat(Function, Width);
    if (IROp->Size == IR::OpSize::i64Bit) {
      Function.I64Const(0);
      Require(Function.I64x2ReplaceLane(1), "Wasm64 VDupElement could not clear its 64-bit result upper half");
    }
    Function.LocalSet(VectorDestinationLocal(CodeNode));
    return;
  }
  default: Require(false, "Wasm64 vector-transfer lowering received unsupported opcode {}", IR::GetName(IROp->Op)); return;
  }
}

} // namespace FEXCore::CPU::Wasm64
