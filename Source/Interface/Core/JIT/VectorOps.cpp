// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "PureStoreSpanProbe.h"
#include "Interface/Core/Runtime/GuestMemoryCache.h"
#include "VectorState.h"

#include <array>
#include <bit>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr uint32_t VectorWidthBytes = 16;

  uint32_t VectorRegisterSizeBytes(IR::OpSize Size, const char* Operation) {
    switch (Size) {
    case IR::OpSize::i64Bit: return 8;
    case IR::OpSize::i128Bit: return VectorWidthBytes;
    default:
      Require(false, "Wasm64 {} supports only 64/128-bit vector registers (got {})", Operation, static_cast<uint8_t>(Size));
      return 0;
    }
  }

  void Require128BitVector(IR::OpSize Size, const char* Operation) {
    Require(Size == IR::OpSize::i128Bit, "Wasm64 {} supports only 128-bit vectors", Operation);
  }

  void EmitClearVectorUpper64(CodeEmitter::FunctionEmitter& Function, IR::OpSize Size, const char* Operation) {
    if (Size == IR::OpSize::i64Bit) {
      Function.I64Const(0);
      Require(Function.I64x2ReplaceLane(1), "Wasm64 {} could not clear the upper half of a 64-bit vector", Operation);
    }
  }

  uint32_t VectorDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination(CodeNode);
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 allocated FPR result {} is out of range", Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 fixed FPR result {} is out of range", Destination.Reg);
    } else {
      Require(false, "Wasm64 vector result must use an allocated or fixed FPR local");
    }
    return LocalForRegister(Destination);
  }

  uint32_t VectorIntegerElementBytes(IR::OpSize ElementSize, const char* Operation) {
    const uint32_t Bytes = static_cast<uint8_t>(ElementSize);
    Require(Bytes == 1 || Bytes == 2 || Bytes == 4 || Bytes == 8, "Wasm64 {} supports only 8/16/32/64-bit integer lanes (got {} bytes)",
            Operation, Bytes);
    return Bytes;
  }

  void EmitZeroVector(CodeEmitter::FunctionEmitter& Function) {
    Function.I64Const(0);
    Function.I64x2Splat();
  }

  void EmitNamedVectorConstant(CodeEmitter::FunctionEmitter& Function, uint32_t FrameParam, IR::NamedVectorConstant Constant,
                               const void* NamedVectorConstants = nullptr) {
    if (Constant == IR::NamedVectorConstant::NAMED_VECTOR_ZERO) {
      EmitZeroVector(Function);
      return;
    }

    const uint32_t Index = static_cast<uint32_t>(Constant);
    Require(Index < IR::NamedVectorConstant::NAMED_VECTOR_CONST_POOL_MAX, "Wasm64 named vector constant {} is not backed by the frame table", Index);

    if (NamedVectorConstants != nullptr) {
      std::array<uint8_t, VectorWidthBytes> Bytes {};
      const auto* Table = static_cast<const uint8_t*>(NamedVectorConstants);
      std::memcpy(Bytes.data(), Table + static_cast<size_t>(Index) * VectorWidthBytes, Bytes.size());
      Function.V128Const(Bytes);
      return;
    }

    constexpr uint64_t TableOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.NamedVectorConstants);
    const uint64_t Offset = TableOffset + static_cast<uint64_t>(Index) * VectorWidthBytes;
    Function.LocalGet(FrameParam);
    Require(Function.V128Load(Offset, 4), "Wasm64 could not encode named vector constant {} load", Index);
  }

  void EmitVectorImmediate(CodeEmitter::FunctionEmitter& Function, const IR::IROp_Header* IROp, const IR::IROp_VectorImm* Op) {
    const uint32_t RegisterBytes = VectorRegisterSizeBytes(IROp->Size, "VectorImm");

    const uint32_t ElementBytes = static_cast<uint8_t>(IROp->ElementSize);
    Require(ElementBytes == 1 || ElementBytes == 2 || ElementBytes == 4 || ElementBytes == 8,
            "Wasm64 VectorImm has unsupported element size {}", ElementBytes);
    const uint32_t ElementBits = ElementBytes * 8;
    Require(Op->ShiftAmount < ElementBits, "Wasm64 VectorImm shift {} exceeds {}-bit element", Op->ShiftAmount, ElementBits);

    uint64_t Element = 0;
    if (Op->Do64BitExpansion) {
      Require(ElementBytes == 8, "Wasm64 VectorImm 64-bit expansion requires 64-bit element size");
      for (uint32_t Bit = 0; Bit < 8; ++Bit) {
        if ((Op->Immediate >> Bit) & 1u) {
          Element |= (uint64_t {0xFF} << (Bit * 8));
        }
      }
      Element <<= Op->ShiftAmount;
    } else {
      Element = static_cast<uint64_t>(Op->Immediate) << Op->ShiftAmount;
      if (ElementBits < 64) {
        Element &= (uint64_t {1} << ElementBits) - 1;
      }
    }

    std::array<uint8_t, VectorWidthBytes> Bytes {};
    for (uint32_t Byte = 0; Byte < RegisterBytes; ++Byte) {
      const uint32_t ElementByte = Byte % ElementBytes;
      Bytes[Byte] = static_cast<uint8_t>(Element >> (ElementByte * 8));
    }
    Function.V128Const(Bytes);
  }

  void EmitVectorValue(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Value, uint64_t GuestEntry,
                       IR::OpSize ConsumerSize, const char* Operation) {
    (void)GuestEntry;
    const uint32_t ConsumerBytes = VectorRegisterSizeBytes(ConsumerSize, Operation);
    Require(!Value.IsInvalid(), "Wasm64 {} received an invalid vector SSA operand", Operation);

    if (!Value.IsImmediate()) {
      const auto SourceSize = IR.GetOp<IR::IROp_Header>(Value)->Size;
      const uint32_t SourceBytes = VectorRegisterSizeBytes(SourceSize, Operation);
      Require(SourceBytes >= ConsumerBytes, "Wasm64 {} vector source is narrower than its {}-byte consumer (source={})", Operation,
              ConsumerBytes, SourceBytes);
    }

    EmitFPRValue(Function, IR, Value);
    EmitClearVectorUpper64(Function, ConsumerSize, Operation);
  }

  uint32_t FPRAccessBytes(IR::OpSize Size, const char* Operation) {
    switch (Size) {
    case IR::OpSize::i8Bit: return 1;
    case IR::OpSize::i16Bit: return 2;
    case IR::OpSize::i32Bit: return 4;
    case IR::OpSize::i64Bit: return 8;
    case IR::OpSize::i128Bit: return 16;
    case IR::OpSize::i256Bit: Require(false, "Wasm64 {} does not support FPR256", Operation); return 0;
    default: Require(false, "Wasm64 {} has unsupported FPR size {}", Operation, static_cast<uint8_t>(Size)); return 0;
    }
  }

  void ValidateVectorContextAccess(uint32_t Offset, uint32_t AccessBytes) {
    Require(Offset <= sizeof(FEXCore::Core::CPUState) && AccessBytes <= sizeof(FEXCore::Core::CPUState) - Offset,
            "Wasm64 vector context access is outside CPUState (offset={}, size={})", Offset, AccessBytes);

    constexpr uint32_t GPRBegin = offsetof(FEXCore::Core::CPUState, gregs[0]);
    constexpr uint32_t GPREnd = offsetof(FEXCore::Core::CPUState, gregs[16]);
    constexpr uint32_t XMMBegin = offsetof(FEXCore::Core::CPUState, xmm.avx.data[0]);
    constexpr uint32_t XMMEnd = offsetof(FEXCore::Core::CPUState, xmm.avx.data[16]);
    const uint64_t AccessEnd = static_cast<uint64_t>(Offset) + AccessBytes;
    Require(AccessEnd <= GPRBegin || Offset >= GPREnd, "Wasm64 vector context access overlaps guest GPRs (offset={}, size={})", Offset, AccessBytes);
    Require(AccessEnd <= XMMBegin || Offset >= XMMEnd, "Wasm64 vector context access overlaps fixed XMM state (offset={}, size={})", Offset,
            AccessBytes);
  }

  uint32_t FPRSourceLocal(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, const char* Operation, uint32_t& SourceBytes) {
    Require(!Value.IsInvalid(), "Wasm64 {} received an invalid FPR value", Operation);
    const IR::PhysicalRegister Register = Value.IsImmediate() ? IR::PhysicalRegister(Value) : IR::PhysicalRegister(IR.GetNode(Value));
    Require(Register.AsRegClass() == IR::RegClass::FPR || Register.AsRegClass() == IR::RegClass::FPRFixed,
            "Wasm64 {} value is not assigned to an FPR local", Operation);
    if (Register.AsRegClass() == IR::RegClass::FPR) {
      Require(Register.Reg < WasmFPRLocalCount, "Wasm64 {} allocated FPR {} is out of range", Operation, Register.Reg);
    } else {
      Require(Register.Reg < Wasm64FixedFPRCount, "Wasm64 {} fixed FPR {} is out of range", Operation, Register.Reg);
    }

    SourceBytes = VectorWidthBytes;
    if (!Value.IsImmediate()) {
      SourceBytes = FPRAccessBytes(IR.GetOp<IR::IROp_Header>(Value)->Size, Operation);
    }
    return LocalForRegister(Register);
  }

  void EmitFPRScalarLoadOp(CodeEmitter::FunctionEmitter& Function, IR::OpSize Size, uint64_t Offset, uint32_t AlignLog2, bool IsTSO) {
    switch (Size) {
    case IR::OpSize::i8Bit:
      if (IsTSO) {
        Require(Function.I64AtomicLoad8U(Offset), "Wasm64 could not encode a TSO FPR i8 load");
      } else {
        Require(Function.I64Load8U(Offset, AlignLog2), "Wasm64 could not encode an FPR i8 load");
      }
      break;
    case IR::OpSize::i16Bit:
      if (IsTSO) {
        Require(Function.I64AtomicLoad16U(Offset), "Wasm64 could not encode a TSO FPR i16 load");
      } else {
        Require(Function.I64Load16U(Offset, AlignLog2), "Wasm64 could not encode an FPR i16 load");
      }
      break;
    case IR::OpSize::i32Bit:
      if (IsTSO) {
        Require(Function.I64AtomicLoad32U(Offset), "Wasm64 could not encode a TSO FPR i32 load");
      } else {
        Require(Function.I64Load32U(Offset, AlignLog2), "Wasm64 could not encode an FPR i32 load");
      }
      break;
    case IR::OpSize::i64Bit:
      if (IsTSO) {
        Require(Function.I64AtomicLoad(Offset), "Wasm64 could not encode a TSO FPR i64 load");
      } else {
        Require(Function.I64Load(Offset, AlignLog2), "Wasm64 could not encode an FPR i64 load");
      }
      break;
    default: Require(false, "Wasm64 scalar FPR load has unsupported size {}", static_cast<uint8_t>(Size)); return;
    }
    Require(Function.I64x2ReplaceLane(0), "Wasm64 could not zero-extend a scalar FPR load into the low lane");
  }

  void EmitFPRScalarStoreOp(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Value, IR::OpSize Size,
                            uint64_t Offset, uint32_t AlignLog2, bool IsTSO, const char* Operation) {
    uint32_t SourceBytes;
    const uint32_t SourceLocal = FPRSourceLocal(IR, Value, Operation, SourceBytes);
    Function.LocalGet(SourceLocal);
    Require(Function.I64x2ExtractLane(0), "Wasm64 could not extract an FPR low lane for a scalar store");
    const uint32_t StoreBytes = FPRAccessBytes(Size, Operation);
    if (SourceBytes < StoreBytes && SourceBytes < sizeof(uint64_t)) {
      Function.I64Const(static_cast<int64_t>((uint64_t {1} << (SourceBytes * 8)) - 1));
      Function.I64And();
    }

    switch (Size) {
    case IR::OpSize::i8Bit:
      if (IsTSO) {
        Require(Function.I64AtomicStore8(Offset), "Wasm64 could not encode a TSO FPR i8 store");
      } else {
        Require(Function.I64Store8(Offset, AlignLog2), "Wasm64 could not encode an FPR i8 store");
      }
      break;
    case IR::OpSize::i16Bit:
      if (IsTSO) {
        Require(Function.I64AtomicStore16(Offset), "Wasm64 could not encode a TSO FPR i16 store");
      } else {
        Require(Function.I64Store16(Offset, AlignLog2), "Wasm64 could not encode an FPR i16 store");
      }
      break;
    case IR::OpSize::i32Bit:
      if (IsTSO) {
        Require(Function.I64AtomicStore32(Offset), "Wasm64 could not encode a TSO FPR i32 store");
      } else {
        Require(Function.I64Store32(Offset, AlignLog2), "Wasm64 could not encode an FPR i32 store");
      }
      break;
    case IR::OpSize::i64Bit:
      if (IsTSO) {
        Require(Function.I64AtomicStore(Offset), "Wasm64 could not encode a TSO FPR i64 store");
      } else {
        Require(Function.I64Store(Offset, AlignLog2), "Wasm64 could not encode an FPR i64 store");
      }
      break;
    default: Require(false, "Wasm64 scalar FPR store has unsupported size {}", static_cast<uint8_t>(Size)); return;
    }
  }

  void EmitFPR128StoreValue(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Value, const char* Operation) {
    uint32_t SourceBytes;
    const uint32_t SourceLocal = FPRSourceLocal(IR, Value, Operation, SourceBytes);
    if (SourceBytes == VectorWidthBytes) {
      Function.LocalGet(SourceLocal);
      return;
    }
    if (SourceBytes == sizeof(uint64_t)) {
      // Zero the upper 64 bits in-place instead of materializing a full v128.const 0 + extract + replace.
      Function.LocalGet(SourceLocal);
      Function.I64Const(0);
      Require(Function.I64x2ReplaceLane(1), "Wasm64 could not zero-extend an i64 FPR value to i128");
      return;
    }

    EmitZeroVector(Function);
    Function.LocalGet(SourceLocal);
    Require(Function.I64x2ExtractLane(0), "Wasm64 could not extract an FPR low lane for i128 zero extension");
    Function.I64Const(static_cast<int64_t>((uint64_t {1} << (SourceBytes * 8)) - 1));
    Function.I64And();
    Require(Function.I64x2ReplaceLane(0), "Wasm64 could not zero-extend a narrow FPR value to i128");
  }

  bool IsDeadVectorResult(IR::Ref CodeNode, const char* Operation) {
    const IR::PhysicalRegister Destination(CodeNode);
    if (!Destination.IsInvalid()) {
      return false;
    }
    Require(CodeNode->GetUses() == 0, "Wasm64 {} has an unallocated live result", Operation);
    return true;
  }

  void EmitLaneVectorInput(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Value,
                           IR::OpSize ConsumerSize, const char* Operation) {
    const uint32_t ConsumerBytes = VectorRegisterSizeBytes(ConsumerSize, Operation);
    Require(!Value.IsInvalid(), "Wasm64 {} received an invalid vector SSA operand", Operation);
    if (!Value.IsImmediate()) {
      const auto SourceSize = IR.GetOp<IR::IROp_Header>(Value)->Size;
      const uint32_t SourceBytes = VectorRegisterSizeBytes(SourceSize, Operation);
      Require(SourceBytes >= ConsumerBytes, "Wasm64 {} vector source is narrower than its {}-byte consumer (source={})", Operation,
              ConsumerBytes, SourceBytes);
    }
    // Lane-wise ops never leak upper 64 bits into the low 64 bits; output clears upper 64 bits once.
    EmitFPRValue(Function, IR, Value);
  }

  void EmitFPRContextLoad(CodeEmitter::FunctionEmitter& Function, IR::OpSize Size, uint32_t Offset, uint32_t DestinationLocal) {
    if (Size == IR::OpSize::i128Bit) {
      Function.LocalGet(WasmStateParameter);
      Require(Function.V128Load(Offset, 4), "Wasm64 could not encode an FPR i128 context load");
    } else {
      EmitZeroVector(Function);
      Function.LocalGet(WasmStateParameter);
      EmitFPRScalarLoadOp(Function, Size, Offset, 0, false);
    }
    Function.LocalSet(DestinationLocal);
  }
} // namespace

void EmitFPRValue(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Value) {
  uint32_t SourceBytes;
  Function.LocalGet(FPRSourceLocal(IR, Value, "FPR operand", SourceBytes));
}

void EmitVectorValue(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Value, uint64_t GuestEntry) {
  EmitVectorValue(Function, IR, Value, GuestEntry, IR::OpSize::i128Bit, "vector operand");
}

void LoweringContext::Op_Vector(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VMOV: {
    VectorRegisterSizeBytes(IROp->Size, "VMov");
    if (IsDeadVectorResult(CodeNode, "VMov")) return;
    const auto* Op = IR.GetOp<IR::IROp_VMov>(CodeNode);
    const uint32_t DestLocal = VectorDestinationLocal(CodeNode);
    if (IROp->Size == IR::OpSize::i128Bit) {
      uint32_t SourceBytes = 0;
      const uint32_t SourceLocal = FPRSourceLocal(IR, Op->Source, "VMov", SourceBytes);
      if (SourceBytes == VectorWidthBytes && SourceLocal == DestLocal) {
        return;
      }
    }
    EmitVectorValue(Function, IR, Op->Source, GuestEntry, IROp->Size, "VMov");
    Function.LocalSet(DestLocal);
    return;
  }
  case IR::IROps::OP_VECTORIMM: {
    if (IsDeadVectorResult(CodeNode, "VectorImm")) return;
    const auto* Op = IR.GetOp<IR::IROp_VectorImm>(CodeNode);
    EmitVectorImmediate(Function, IROp, Op);
    Function.LocalSet(VectorDestinationLocal(CodeNode));
    return;
  }
  case IR::IROps::OP_LOADNAMEDVECTORCONSTANT: {
    VectorRegisterSizeBytes(IROp->Size, "LoadNamedVectorConstant");
    if (IsDeadVectorResult(CodeNode, "LoadNamedVectorConstant")) return;
    const auto* Op = IR.GetOp<IR::IROp_LoadNamedVectorConstant>(CodeNode);
    EmitNamedVectorConstant(Function, WasmStateParameter, Op->Constant,
                            SystemImports != nullptr ? SystemImports->NamedVectorConstants : nullptr);
    if (Op->Constant != IR::NamedVectorConstant::NAMED_VECTOR_ZERO) {
      EmitClearVectorUpper64(Function, IROp->Size, "LoadNamedVectorConstant");
    }
    Function.LocalSet(VectorDestinationLocal(CodeNode));
    return;
  }
  case IR::IROps::OP_VADD: {
    VectorRegisterSizeBytes(IROp->Size, "VAdd");
    if (IsDeadVectorResult(CodeNode, "VAdd")) return;
    const auto* Op = IR.GetOp<IR::IROp_VAdd>(CodeNode);
    const uint32_t ElementBytes = VectorIntegerElementBytes(IROp->ElementSize, "VAdd");
    EmitLaneVectorInput(Function, IR, Op->Vector1, IROp->Size, "VAdd");
    EmitLaneVectorInput(Function, IR, Op->Vector2, IROp->Size, "VAdd");
    switch (ElementBytes) {
    case 1: Function.I8x16Add(); break;
    case 2: Function.I16x8Add(); break;
    case 4: Function.I32x4Add(); break;
    case 8: Function.I64x2Add(); break;
    default: Require(false, "unreachable VAdd lane size {}", ElementBytes); return;
    }
    EmitClearVectorUpper64(Function, IROp->Size, "VAdd");
    Function.LocalSet(VectorDestinationLocal(CodeNode));
    return;
  }
  case IR::IROps::OP_VSUB: {
    VectorRegisterSizeBytes(IROp->Size, "VSub");
    if (IsDeadVectorResult(CodeNode, "VSub")) return;
    const auto* Op = IR.GetOp<IR::IROp_VSub>(CodeNode);
    const uint32_t ElementBytes = VectorIntegerElementBytes(IROp->ElementSize, "VSub");
    if (IsSameOperand(Op->Vector1, Op->Vector2)) {
      EmitZeroVector(Function);
      Function.LocalSet(VectorDestinationLocal(CodeNode));
      return;
    }
    EmitLaneVectorInput(Function, IR, Op->Vector1, IROp->Size, "VSub");
    EmitLaneVectorInput(Function, IR, Op->Vector2, IROp->Size, "VSub");
    switch (ElementBytes) {
    case 1: Function.I8x16Sub(); break;
    case 2: Function.I16x8Sub(); break;
    case 4: Function.I32x4Sub(); break;
    case 8: Function.I64x2Sub(); break;
    default: Require(false, "unreachable VSub lane size {}", ElementBytes); return;
    }
    EmitClearVectorUpper64(Function, IROp->Size, "VSub");
    Function.LocalSet(VectorDestinationLocal(CodeNode));
    return;
  }
  case IR::IROps::OP_VAND: {
    VectorRegisterSizeBytes(IROp->Size, "VAnd");
    if (IsDeadVectorResult(CodeNode, "VAnd")) return;
    const auto* Op = IR.GetOp<IR::IROp_VAnd>(CodeNode);
    const uint32_t DestLocal = VectorDestinationLocal(CodeNode);
    if (IsSameOperand(Op->Vector1, Op->Vector2)) {
      if (IROp->Size == IR::OpSize::i128Bit) {
        uint32_t SourceBytes = 0;
        if (FPRSourceLocal(IR, Op->Vector1, "VAnd", SourceBytes) == DestLocal && SourceBytes == VectorWidthBytes) {
          return;
        }
      }
      EmitVectorValue(Function, IR, Op->Vector1, GuestEntry, IROp->Size, "VAnd");
    } else {
      EmitLaneVectorInput(Function, IR, Op->Vector1, IROp->Size, "VAnd");
      EmitLaneVectorInput(Function, IR, Op->Vector2, IROp->Size, "VAnd");
      Function.V128And();
      EmitClearVectorUpper64(Function, IROp->Size, "VAnd");
    }
    Function.LocalSet(DestLocal);
    return;
  }
  case IR::IROps::OP_VANDN: {
    VectorRegisterSizeBytes(IROp->Size, "VAndn");
    if (IsDeadVectorResult(CodeNode, "VAndn")) return;
    const auto* Op = IR.GetOp<IR::IROp_VAndn>(CodeNode);
    if (IsSameOperand(Op->Vector1, Op->Vector2)) {
      EmitZeroVector(Function);
      Function.LocalSet(VectorDestinationLocal(CodeNode));
      return;
    }
    // FEX IR defines Vector1 & ~Vector2 (matching AArch64 BIC's operand order).
    EmitLaneVectorInput(Function, IR, Op->Vector1, IROp->Size, "VAndn");
    EmitLaneVectorInput(Function, IR, Op->Vector2, IROp->Size, "VAndn");
    Function.V128AndNot();
    EmitClearVectorUpper64(Function, IROp->Size, "VAndn");
    Function.LocalSet(VectorDestinationLocal(CodeNode));
    return;
  }
  case IR::IROps::OP_VOR: {
    VectorRegisterSizeBytes(IROp->Size, "VOr");
    if (IsDeadVectorResult(CodeNode, "VOr")) return;
    const auto* Op = IR.GetOp<IR::IROp_VOr>(CodeNode);
    const uint32_t DestLocal = VectorDestinationLocal(CodeNode);
    if (IsSameOperand(Op->Vector1, Op->Vector2)) {
      if (IROp->Size == IR::OpSize::i128Bit) {
        uint32_t SourceBytes = 0;
        if (FPRSourceLocal(IR, Op->Vector1, "VOr", SourceBytes) == DestLocal && SourceBytes == VectorWidthBytes) {
          return;
        }
      }
      EmitVectorValue(Function, IR, Op->Vector1, GuestEntry, IROp->Size, "VOr");
    } else {
      EmitLaneVectorInput(Function, IR, Op->Vector1, IROp->Size, "VOr");
      EmitLaneVectorInput(Function, IR, Op->Vector2, IROp->Size, "VOr");
      Function.V128Or();
      EmitClearVectorUpper64(Function, IROp->Size, "VOr");
    }
    Function.LocalSet(DestLocal);
    return;
  }
  case IR::IROps::OP_VORN: {
    VectorRegisterSizeBytes(IROp->Size, "VOrn");
    if (IsDeadVectorResult(CodeNode, "VOrn")) return;
    const auto* Op = IR.GetOp<IR::IROp_VOrn>(CodeNode);
    EmitLaneVectorInput(Function, IR, Op->Vector1, IROp->Size, "VOrn");
    EmitLaneVectorInput(Function, IR, Op->Vector2, IROp->Size, "VOrn");
    Function.V128Not();
    Function.V128Or();
    EmitClearVectorUpper64(Function, IROp->Size, "VOrn");
    Function.LocalSet(VectorDestinationLocal(CodeNode));
    return;
  }
  case IR::IROps::OP_VNOT: {
    if (IsDeadVectorResult(CodeNode, "VNot")) return;
    const auto* Op = IR.GetOp<IR::IROp_VNot>(CodeNode);
    if (IROp->Size == IR::OpSize::i32Bit) {
      Require(!Op->Vector.IsInvalid(), "Wasm64 VNot received an invalid 32-bit FPR source");
      if (!Op->Vector.IsImmediate()) {
        const uint32_t SourceBytes = FPRAccessBytes(IR.GetOp<IR::IROp_Header>(Op->Vector)->Size, "VNot");
        Require(SourceBytes >= sizeof(uint32_t), "Wasm64 VNot source is narrower than its 32-bit result");
      }
      EmitFPRValue(Function, IR, Op->Vector);
      Function.V128Not();
      constexpr std::array<uint8_t, VectorWidthBytes> Low32Mask {0xff, 0xff, 0xff, 0xff};
      Function.V128Const(Low32Mask);
      Function.V128And();
    } else {
      VectorRegisterSizeBytes(IROp->Size, "VNot");
      EmitLaneVectorInput(Function, IR, Op->Vector, IROp->Size, "VNot");
      Function.V128Not();
      EmitClearVectorUpper64(Function, IROp->Size, "VNot");
    }
    Function.LocalSet(VectorDestinationLocal(CodeNode));
    return;
  }
  case IR::IROps::OP_VBSL: {
    VectorRegisterSizeBytes(IROp->Size, "VBSL");
    if (IsDeadVectorResult(CodeNode, "VBSL")) return;
    const auto* Op = IR.GetOp<IR::IROp_VBSL>(CodeNode);
    if (IsSameOperand(Op->VectorTrue, Op->VectorFalse)) {
      EmitVectorValue(Function, IR, Op->VectorTrue, GuestEntry, IROp->Size, "VBSL");
      Function.LocalSet(VectorDestinationLocal(CodeNode));
      return;
    }
    // Wasm bitselect consumes True, False, Mask; FEX IR stores Mask, True, False.
    EmitLaneVectorInput(Function, IR, Op->VectorTrue, IROp->Size, "VBSL");
    EmitLaneVectorInput(Function, IR, Op->VectorFalse, IROp->Size, "VBSL");
    EmitLaneVectorInput(Function, IR, Op->VectorMask, IROp->Size, "VBSL");
    Function.V128Bitselect();
    EmitClearVectorUpper64(Function, IROp->Size, "VBSL");
    Function.LocalSet(VectorDestinationLocal(CodeNode));
    return;
  }
  case IR::IROps::OP_VXOR: {
    VectorRegisterSizeBytes(IROp->Size, "VXor");
    if (IsDeadVectorResult(CodeNode, "VXor")) return;
    const auto* Op = IR.GetOp<IR::IROp_VXor>(CodeNode);
    if (IsSameOperand(Op->Vector1, Op->Vector2)) {
      EmitZeroVector(Function);
      Function.LocalSet(VectorDestinationLocal(CodeNode));
      return;
    }
    EmitLaneVectorInput(Function, IR, Op->Vector1, IROp->Size, "VXor");
    EmitLaneVectorInput(Function, IR, Op->Vector2, IROp->Size, "VXor");
    Function.V128Xor();
    EmitClearVectorUpper64(Function, IROp->Size, "VXor");
    Function.LocalSet(VectorDestinationLocal(CodeNode));
    return;
  }
  case IR::IROps::OP_LOADREGISTER: {
    const auto* Op = IR.GetOp<IR::IROp_LoadRegister>(CodeNode);
    Require(Op->Class == IR::RegClass::FPR, "Wasm64 vector LoadRegister requires FPR class");
    Require128BitVector(IROp->Size, "FPR LoadRegister");
    Require(Op->Reg < Wasm64FixedFPRCount, "Wasm64 guest XMM load index {} is out of range", Op->Reg);

    // FEX's real register allocator lowers an FPR LoadRegister directly onto
    // the corresponding fixed guest register. In that case the value is
    // already in the destination local. Keep the allocated-FPR path as well
    // for post-RA IR producers that materialize a separate result local.
    const IR::PhysicalRegister Destination(CodeNode);
    if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg == Op->Reg, "Wasm64 FPR LoadRegister XMM{} aliases fixed XMM{}", Op->Reg, Destination.Reg);
      return;
    }

    Require(Destination.AsRegClass() == IR::RegClass::FPR && Destination.Reg < WasmFPRLocalCount, "Wasm64 FPR LoadRegister result must use "
                                                                                                  "an allocated or matching fixed FPR "
                                                                                                  "local");
    Function.LocalGet(WasmFixedFPRLocalBase + Op->Reg);
    Function.LocalSet(LocalForRegister(Destination));
    return;
  }
  case IR::IROps::OP_STOREREGISTER: {
    const auto* Op = IR.GetOp<IR::IROp_StoreRegister>(CodeNode);
    const IR::PhysicalRegister Destination(CodeNode);
    Require(Destination.AsRegClass() == IR::RegClass::FPRFixed && Destination.Reg < Wasm64FixedFPRCount, "Wasm64 vector StoreRegister "
                                                                                                         "requires a fixed guest XMM "
                                                                                                         "destination");
    Require128BitVector(IROp->Size, "FPR StoreRegister");
    const uint32_t DestLocal = WasmFixedFPRLocalBase + Destination.Reg;
    uint32_t SourceBytes = 0;
    const uint32_t SourceLocal = FPRSourceLocal(IR, Op->Value, "FPR StoreRegister", SourceBytes);
    if (SourceBytes == VectorWidthBytes && SourceLocal == DestLocal) {
      return;
    }
    EmitVectorValue(Function, IR, Op->Value, GuestEntry);
    Function.LocalSet(DestLocal);
    return;
  }
  case IR::IROps::OP_LOADCONTEXT: {
    const auto* Op = IR.GetOp<IR::IROp_LoadContext>(CodeNode);
    Require(Op->Class == IR::RegClass::FPR, "Wasm64 vector LoadContext requires FPR class");
    if (CacheExtVec) {
      if (const auto ExtIdx = TryGetExtVecIndex(Op->Offset, IROp->Size)) {
        Function.LocalGet(WasmExtVecLocalBase + *ExtIdx);
        Function.LocalSet(VectorDestinationLocal(CodeNode));
        return;
      }
    }
    const uint32_t AccessBytes = FPRAccessBytes(IROp->Size, "FPR LoadContext");
    ValidateVectorContextAccess(Op->Offset, AccessBytes);
    if (ContextAccessOverlapsRawFlags(Op->Offset, AccessBytes)) {
      EmitFlushContextRawFlags(Function);
    }
    EmitFPRContextLoad(Function, IROp->Size, Op->Offset, VectorDestinationLocal(CodeNode));
    return;
  }
  case IR::IROps::OP_STORECONTEXT: {
    const auto* Op = IR.GetOp<IR::IROp_StoreContext>(CodeNode);
    Require(Op->Class == IR::RegClass::FPR, "Wasm64 vector StoreContext requires FPR class");
    if (CacheExtVec) {
      if (const auto ExtIdx = TryGetExtVecIndex(Op->Offset, IROp->Size)) {
        EmitFPR128StoreValue(Function, IR, Op->Value, "FPR StoreContext");
        Function.LocalSet(WasmExtVecLocalBase + *ExtIdx);
        return;
      }
    }
    const uint32_t AccessBytes = FPRAccessBytes(IROp->Size, "FPR StoreContext");
    ValidateVectorContextAccess(Op->Offset, AccessBytes);
    const bool OverlapsRawFlags = ContextAccessOverlapsRawFlags(Op->Offset, AccessBytes);
    if (OverlapsRawFlags) {
      EmitFlushContextRawFlags(Function);
    }
    Function.LocalGet(WasmStateParameter);
    if (IROp->Size == IR::OpSize::i128Bit) {
      EmitFPR128StoreValue(Function, IR, Op->Value, "FPR StoreContext");
      Require(Function.V128Store(Op->Offset, 4), "Wasm64 could not encode an FPR i128 context store");
    } else {
      EmitFPRScalarStoreOp(Function, IR, Op->Value, IROp->Size, Op->Offset, 0, false, "FPR StoreContext");
    }
    if (OverlapsRawFlags) {
      EmitReloadContextRawFlags(Function);
    }
    return;
  }
  case IR::IROps::OP_LOADMEM: {
    const auto* Op = IR.GetOp<IR::IROp_LoadMem>(CodeNode);
    Require(Op->Class == IR::RegClass::FPR, "Wasm64 vector LoadMem requires FPR class");
    const uint32_t AccessBytes = FPRAccessBytes(IROp->Size, "FPR LoadMem");
    if (Span.Next < Span.Count) {
      Require(!Span.NextIsStore() && Span.NextIsVector() && IROp->Size == IR::OpSize::i128Bit,
              "Wasm64 span lost its vector load");
      const uint32_t HostPtrLocal = Span.NextUsesSecondStream() ? WasmMemFastValLocal : WasmMemFastPtrLocal;
      const uint32_t Disp = Span.Offsets[Span.Next++];
      const uint32_t DestLocal = VectorDestinationLocal(CodeNode);
      auto EmitSlow = [&]() {
        EmitMemoryAddress(Function, IR, Op->Addr, Op->Offset, Op->OffsetType, Op->OffsetScale, GuestEntry);
        EmitGuestMemoryVectorLoad(*this, IROp->Size, 0, !HasMruPageCache);
        Function.LocalSet(DestLocal);
      };
      auto EmitFast = [&]() {
        const bool UsePtr32 = (HostPtrLocal == WasmMemFastPtrLocal) && Span.Stream0Ptr32Valid;
        if (UsePtr32) {
          Function.SetAddressMode(CodeEmitter::ModuleConfig {
              CodeEmitter::TableIndexWidth::I32,
              CodeEmitter::MemoryAddressWidth::I64});
        }
        Function.LocalGet(UsePtr32 ? WasmMemFastPtr32Local : HostPtrLocal);
        Require(Function.V128Load(Disp, 0), "Wasm64 span vector load128");
        if (UsePtr32) {
          Function.SetAddressMode(CodeEmitter::ModuleConfig {
              CodeEmitter::TableIndexWidth::I32,
              CodeEmitter::MemoryAddressWidth::I32});
        }
        Function.LocalSet(DestLocal);
      };
      if (Span.Mode == MemorySpan::EmitMode::Fast) {
        EmitFast();
      } else if (Span.Mode == MemorySpan::EmitMode::Slow) {
        EmitSlow();
      } else {
        Function.LocalGet(WasmMemFastPtrLocal);
        Function.I64Eqz();
        Function.IfUnlikely();
        EmitSlow();
        if (Span.Stream0Ptr32Valid) {
          Function.I64Const(0);
          Function.LocalSet(WasmMemFastPtrLocal);
        }
        Function.Else();
        EmitFast();
        Function.End();
        if (Span.Next >= Span.Count) {
          Span.Stream0Ptr32Valid = false;
        }
      }
      return;
    }
    uint32_t FlatDisp = 0;
    if (!HasMruPageCache && TryExtractFlatConstOffset(*this, Op->Offset, Op->OffsetType, Op->OffsetScale, FlatDisp)) {
      EmitValue(Function, IR, Op->Addr, GuestEntry);
      EmitGuestMemoryVectorLoad(*this, IROp->Size, FlatDisp);
      Function.LocalSet(VectorDestinationLocal(CodeNode));
      return;
    }
    EmitMemoryAddress(Function, IR, Op->Addr, Op->Offset, Op->OffsetType, Op->OffsetScale, GuestEntry);
    if (HasHoistedStackPage && GuestAddressSize == IR::OpSize::i64Bit) {
      const uint32_t BaseLocal = ResolveBaseLocal(Op->Addr);
      const bool IsX86Stack = (StackBaseLocal == (WasmFixedRegisterLocalBase + FEXCore::X86State::REG_RSP));
      const bool IsStackBase =
        (BaseLocal == StackBaseLocal) ||
        (IsX86Stack && BaseLocal == (WasmFixedRegisterLocalBase + FEXCore::X86State::REG_RBP));
      if (IsStackBase) {
        const uint32_t DestLocal = VectorDestinationLocal(CodeNode);
        Function.LocalTee(WasmMemFastAddrLocal);
        Function.LocalGet(WasmStackGuestPageLocal);
        Function.I64Sub();
        Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - AccessBytes));
        Function.I64LeU();
        Function.IfLikely();
        Function.LocalGet(WasmMemFastAddrLocal);
        Function.LocalGet(WasmStackHostDeltaLocal);
        Function.I64Add();
        // H3-w284: Keep hostPtr on the operand stack for i128Bit V128Load,
        // eliminating a dead local.set + local.get WasmMemFastPtrLocal pair.
        if (IROp->Size == IR::OpSize::i128Bit) {
          Require(Function.V128Load(0, 0), "Wasm64 stack vector load128");
        } else {
          Function.LocalSet(WasmMemFastPtrLocal);
          EmitZeroVector(Function);
          Function.LocalGet(WasmMemFastPtrLocal);
          EmitFPRScalarLoadOp(Function, IROp->Size, 0, 0, false);
        }
        Function.LocalSet(DestLocal);
        Function.Else();
        Function.LocalGet(WasmMemFastAddrLocal);
        EmitGuestMemoryVectorLoad(*this, IROp->Size, 0, !HasMruPageCache);
        Function.LocalSet(DestLocal);
        Function.End();
        return;
      }
    }
    if (HasMruPageCache && FastMem && GuestAddressSize == IR::OpSize::i64Bit) {
      const uint32_t DestLocal = VectorDestinationLocal(CodeNode);
      auto EmitFPRHostLoad = [&]() {
        if (IROp->Size == IR::OpSize::i128Bit) {
          Function.LocalGet(WasmMemFastPtrLocal);
          Require(Function.V128Load(0, 0), "Wasm64 MRU vector load128");
        } else {
          EmitZeroVector(Function);
          Function.LocalGet(WasmMemFastPtrLocal);
          EmitFPRScalarLoadOp(Function, IROp->Size, 0, 0, false);
        }
        Function.LocalSet(DestLocal);
      };

      if (HasMultiPageBucketMru) {
        const uint32_t Bucket = LoweringContext::ExtractStaticPageBucket(IR, Op->Addr, Op->Offset);
        const auto [BucketPageLocal, BucketDeltaLocal] = LoweringContext::GetBucketReadMruLocals(Bucket);
        Function.LocalTee(WasmMemFastAddrLocal);
        Function.LocalGet(BucketPageLocal);
        Function.I64Sub();
        Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - AccessBytes));
        Function.I64LeU();
        Function.IfLikely();
        Function.LocalGet(WasmMemFastAddrLocal);
        Function.LocalGet(BucketDeltaLocal);
        Function.I64Add();
        if (IROp->Size == IR::OpSize::i128Bit) {
          Require(Function.V128Load(0, 0), "Wasm64 MRU vector load128");
          Function.LocalSet(DestLocal);
        } else {
          Function.LocalSet(WasmMemFastPtrLocal);
          EmitFPRHostLoad();
        }
        Function.Else();
        if (MruMissBreakDepth.has_value()) {
          Require(Function.Br(Function.CurrentControlDepth() - *MruMissBreakDepth),
                  "Wasm64 vector bucket MRU miss break to cold loop tail");
          if (MruMissBreakEmitted) {
            *MruMissBreakEmitted = true;
          }
          Function.End();
          return;
        }
        Function.LocalGet(WasmMemFastAddrLocal);
        Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - AccessBytes));
        Function.LocalGet(WasmPageCacheLocal);
        Function.LocalGet(WasmMemorySeqReadTagLocal);
        FastMem->EmitCall(Function, WasmFastMemKind::ProbeReadSpan, 0);
        Function.LocalTee(WasmMemFastPtrLocal);
        Function.I64Eqz();
        Function.IfUnlikely();
        Function.LocalGet(WasmMemFastAddrLocal);
        EmitGuestMemoryVectorLoad(*this, IROp->Size, 0, false);
        Function.LocalSet(DestLocal);
        Function.Else();
        EmitSetMaskedPageFromAddr(Op->Addr, Op->Offset, BucketPageLocal);
        Function.LocalGet(WasmMemFastPtrLocal);
        Function.LocalGet(WasmMemFastAddrLocal);
        Function.I64Sub();
        Function.LocalSet(BucketDeltaLocal);
        InvalidateVerifiedSpansForDelta(BucketDeltaLocal);
        EmitFPRHostLoad();
        Function.End();
        Function.End();
        return;
      }

      bool FallbackPreferWrite = false;
      if (!Op->Addr.IsInvalid()) {
        const IR::PhysicalRegister Reg =
          Op->Addr.IsImmediate() ? IR::PhysicalRegister(Op->Addr) : IR::PhysicalRegister(IR.GetNode(Op->Addr));
        FallbackPreferWrite = Reg.AsRegClass() == IR::RegClass::GPRFixed &&
                              (Reg.Reg == FEXCore::X86State::REG_RBP || Reg.Reg == FEXCore::X86State::REG_RSP);
      }
      uint32_t FirstPageLocal = 0, FirstDeltaLocal = 0, SecondPageLocal = 0, SecondDeltaLocal = 0;
      const uint32_t ReadBaseLocal = ResolveBaseLocal(Op->Addr);
      const bool DirectQuadSlot =
        IsQuadReadMruBase(ReadBaseLocal) && !IsStoreBaseLocal(ReadBaseLocal) && !FallbackPreferWrite;
      GetReadMruLocals(ReadBaseLocal, FallbackPreferWrite,
                       FirstPageLocal, FirstDeltaLocal, SecondPageLocal, SecondDeltaLocal);

      Function.LocalTee(WasmMemFastAddrLocal);
      Function.LocalGet(FirstPageLocal);
      Function.I64Sub();
      Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - AccessBytes));
      Function.I64LeU();
      Function.If();
      Function.LocalGet(WasmMemFastAddrLocal);
      Function.LocalGet(FirstDeltaLocal);
      Function.I64Add();
      // Z2-w296: Keep computed host pointer on stack for i128Bit v128.load (-4 B/site).
      if (IROp->Size == IR::OpSize::i128Bit) {
        Require(Function.V128Load(0, 0), "Wasm64 MRU vector load128");
        Function.LocalSet(DestLocal);
      } else {
        Function.LocalSet(WasmMemFastPtrLocal);
        EmitFPRHostLoad();
      }
      Function.Else();
      if (!DirectQuadSlot) {
        Function.LocalGet(WasmMemFastAddrLocal);
        Function.LocalGet(SecondPageLocal);
        Function.I64Sub();
        Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - AccessBytes));
        Function.I64LeU();
        Function.IfLikely();
        Function.LocalGet(WasmMemFastAddrLocal);
        Function.LocalGet(SecondDeltaLocal);
        Function.I64Add();
        // Z2-w296: Keep computed host pointer on stack for i128Bit v128.load (-4 B/site).
        if (IROp->Size == IR::OpSize::i128Bit) {
          Require(Function.V128Load(0, 0), "Wasm64 MRU2 vector load128");
          Function.LocalSet(DestLocal);
        } else {
          Function.LocalSet(WasmMemFastPtrLocal);
          EmitFPRHostLoad();
        }
        Function.Else();
      }
      if (MruMissBreakDepth.has_value()) {
        Require(Function.Br(Function.CurrentControlDepth() - *MruMissBreakDepth),
                "Wasm64 vector MRU miss break to cold loop tail");
        if (MruMissBreakEmitted) {
          *MruMissBreakEmitted = true;
        }
        if (!DirectQuadSlot) {
          Function.End();
        }
        Function.End();
        return;
      }
      Function.LocalGet(WasmMemFastAddrLocal);
      Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - AccessBytes));
      Function.LocalGet(WasmPageCacheLocal);
      Function.LocalGet(WasmMemorySeqReadTagLocal);
      FastMem->EmitCall(Function, WasmFastMemKind::ProbeReadSpan, 0);
      Function.LocalTee(WasmMemFastPtrLocal);
      Function.I64Eqz();
      Function.IfUnlikely();
      Function.LocalGet(WasmMemFastAddrLocal);
      EmitGuestMemoryVectorLoad(*this, IROp->Size, 0, false);
      Function.LocalSet(DestLocal);
      Function.Else();
      if (!DirectQuadSlot) {
        Function.LocalGet(WasmMruReadPageLocal);
        Function.LocalSet(WasmMruRead2PageLocal);
        Function.LocalGet(WasmMruReadDeltaLocal);
        Function.LocalSet(WasmMruRead2DeltaLocal);
      }
      EmitSetMaskedPageFromAddr(Op->Addr, Op->Offset, DirectQuadSlot ? FirstPageLocal : WasmMruReadPageLocal);
      Function.LocalGet(WasmMemFastPtrLocal);
      Function.LocalGet(WasmMemFastAddrLocal);
      Function.I64Sub();
      Function.LocalSet(DirectQuadSlot ? FirstDeltaLocal : WasmMruReadDeltaLocal);
      InvalidateVerifiedSpansForDelta(DirectQuadSlot ? FirstDeltaLocal : WasmMruReadDeltaLocal);
      if (!DirectQuadSlot) {
        InvalidateVerifiedSpansForDelta(WasmMruRead2DeltaLocal);
      }
      EmitFPRHostLoad();
      Function.End();
      if (!DirectQuadSlot) {
        Function.End();
      }
      Function.End();
      return;
    }
    EmitGuestMemoryVectorLoad(*this, IROp->Size);
    Function.LocalSet(VectorDestinationLocal(CodeNode));
    return;
  }
  case IR::IROps::OP_STOREMEM: {
    const auto* Op = IR.GetOp<IR::IROp_StoreMem>(CodeNode);
    Require(Op->Class == IR::RegClass::FPR, "Wasm64 vector StoreMem requires FPR class");
    const uint32_t AccessBytes = FPRAccessBytes(IROp->Size, "FPR StoreMem");
    if (Span.Next < Span.Count) {
      Require(Span.NextIsStore() && Span.NextIsVector() && IROp->Size == IR::OpSize::i128Bit,
              "Wasm64 span lost its vector store");
      const uint32_t HostPtrLocal = Span.NextUsesSecondStream() ? WasmMemFastValLocal : WasmMemFastPtrLocal;
      const uint32_t Disp = Span.Offsets[Span.Next++];
      auto EmitSlow = [&]() {
        EmitMemoryAddress(Function, IR, Op->Addr, Op->Offset, Op->OffsetType, Op->OffsetScale, GuestEntry);
        EmitFPR128StoreValue(Function, IR, Op->Value, "FPR StoreMem");
        EmitGuestMemoryVectorStore(*this, IROp->Size, 0, !HasMruPageCache);
      };
      auto EmitFast = [&]() {
        Function.LocalGet(HostPtrLocal);
        EmitFPR128StoreValue(Function, IR, Op->Value, "FPR Span StoreMem");
        Require(Function.V128Store(Disp, 0), "Wasm64 span vector store128");
      };
      if (Span.Mode == MemorySpan::EmitMode::Fast) {
        EmitFast();
      } else if (Span.Mode == MemorySpan::EmitMode::Slow) {
        EmitSlow();
      } else {
        Function.LocalGet(WasmMemFastPtrLocal);
        Function.I64Eqz();
        Function.IfUnlikely();
        EmitSlow();
        Function.Else();
        EmitFast();
        Function.End();
      }
      return;
    }
    uint32_t FlatDisp = 0;
    if (!HasMruPageCache && TryExtractFlatConstOffset(*this, Op->Offset, Op->OffsetType, Op->OffsetScale, FlatDisp)) {
      EmitValue(Function, IR, Op->Addr, GuestEntry);
      EmitFPR128StoreValue(Function, IR, Op->Value, "FPR StoreMem");
      EmitGuestMemoryVectorStore(*this, IROp->Size, FlatDisp);
      return;
    }
    EmitMemoryAddress(Function, IR, Op->Addr, Op->Offset, Op->OffsetType, Op->OffsetScale, GuestEntry);
    if (HasHoistedStackPage && GuestAddressSize == IR::OpSize::i64Bit) {
      const uint32_t BaseLocal = ResolveBaseLocal(Op->Addr);
      const bool IsX86Stack = (StackBaseLocal == (WasmFixedRegisterLocalBase + FEXCore::X86State::REG_RSP));
      const bool IsStackBase =
        (BaseLocal == StackBaseLocal) ||
        (IsX86Stack && BaseLocal == (WasmFixedRegisterLocalBase + FEXCore::X86State::REG_RBP));
      if (IsStackBase) {
        Function.LocalTee(WasmMemFastAddrLocal);
        Function.LocalGet(WasmStackGuestPageLocal);
        Function.I64Sub();
        Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - AccessBytes));
        Function.I64LeU();
        Function.IfLikely();
        Function.LocalGet(WasmMemFastAddrLocal);
        Function.LocalGet(WasmStackHostDeltaLocal);
        Function.I64Add();
        if (IROp->Size == IR::OpSize::i128Bit) {
          // H3-w285: In w32 mode, wrap hostPtr to i32 BEFORE pushing the v128
          // value so CodeEmitter skips spilling/reloading v128 via a temp local.
          const bool PreWrap32 = (SystemImports != nullptr && SystemImports->UseMem32Table32);
          if (PreWrap32) {
            Function.I32WrapI64();
            Function.SetAddressMode(CodeEmitter::ModuleConfig {
                CodeEmitter::TableIndexWidth::I32,
                CodeEmitter::MemoryAddressWidth::I64});
          }
          EmitFPR128StoreValue(Function, IR, Op->Value, "FPR stack StoreMem");
          Require(Function.V128Store(0, 0), "Wasm64 stack vector store128");
          if (PreWrap32) {
            Function.SetAddressMode(CodeEmitter::ModuleConfig {
                CodeEmitter::TableIndexWidth::I32,
                CodeEmitter::MemoryAddressWidth::I32});
          }
        } else {
          EmitFPRScalarStoreOp(Function, IR, Op->Value, IROp->Size, 0, 0, false, "FPR stack StoreMem");
        }
        Function.Else();
        Function.LocalGet(WasmMemFastAddrLocal);
        EmitFPR128StoreValue(Function, IR, Op->Value, "FPR StoreMem");
        EmitGuestMemoryVectorStore(*this, IROp->Size, 0, !HasMruPageCache);
        Function.End();
        return;
      }
    }
    if (HasMruPageCache && FastMem && GuestAddressSize == IR::OpSize::i64Bit) {
      auto EmitFPRHostStore = [&]() {
        if (IROp->Size == IR::OpSize::i128Bit) {
          // H3-w285: Same w32 pre-wrap for MRU/ProbeWriteSpan v128.store sites.
          const bool PreWrap32 = (SystemImports != nullptr && SystemImports->UseMem32Table32);
          if (PreWrap32) {
            Function.I32WrapI64();
            Function.SetAddressMode(CodeEmitter::ModuleConfig {
                CodeEmitter::TableIndexWidth::I32,
                CodeEmitter::MemoryAddressWidth::I64});
          }
          EmitFPR128StoreValue(Function, IR, Op->Value, "FPR MRU StoreMem");
          Require(Function.V128Store(0, 0), "Wasm64 MRU vector store128");
          if (PreWrap32) {
            Function.SetAddressMode(CodeEmitter::ModuleConfig {
                CodeEmitter::TableIndexWidth::I32,
                CodeEmitter::MemoryAddressWidth::I32});
          }
        } else {
          EmitFPRScalarStoreOp(Function, IR, Op->Value, IROp->Size, 0, 0, false, "FPR MRU StoreMem");
        }
      };

      const auto [WritePageLocal, WriteDeltaLocal] = HasMultiPageBucketMru
        ? LoweringContext::GetBucketWriteMruLocals(
            LoweringContext::ExtractStaticPageBucket(IR, Op->Addr, Op->Offset))
        : GetWriteMruLocals(ResolveBaseLocal(Op->Addr));
      Function.LocalTee(WasmMemFastAddrLocal);
      Function.LocalGet(WritePageLocal);
      Function.I64Sub();
      Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - AccessBytes));
      Function.I64LeU();
      Function.IfLikely();
      Function.LocalGet(WasmMemFastAddrLocal);
      Function.LocalGet(WriteDeltaLocal);
      Function.I64Add();
      EmitFPRHostStore();
      Function.Else();
      if (MruMissBreakDepth.has_value()) {
        Require(Function.Br(Function.CurrentControlDepth() - *MruMissBreakDepth),
                "Wasm64 vector store MRU miss break to cold loop tail");
        if (MruMissBreakEmitted) {
          *MruMissBreakEmitted = true;
        }
        Function.End();
        return;
      }
      EmitInlinePureStoreSpanProbe(Function, WasmMemFastAddrLocal, WasmMemoryPageSize - AccessBytes,
                                   WasmMemFastPtrLocal, WasmPageCacheLocal, WasmMemorySeqReadTagLocal);
      Function.LocalGet(WasmMemFastPtrLocal);
      Function.I64Eqz();
      Function.IfUnlikely();
      Function.LocalGet(WasmMemFastAddrLocal);
      EmitFPR128StoreValue(Function, IR, Op->Value, "FPR StoreMem");
      EmitGuestMemoryVectorStore(*this, IROp->Size, 0, false);
      Function.Else();
      EmitSetMaskedPageFromAddr(Op->Addr, Op->Offset, WritePageLocal);
      Function.LocalGet(WasmMemFastPtrLocal);
      Function.LocalGet(WasmMemFastAddrLocal);
      Function.I64Sub();
      Function.LocalSet(WriteDeltaLocal);
      InvalidateVerifiedSpansForDelta(WriteDeltaLocal);
      Function.LocalGet(WasmMemFastPtrLocal);
      EmitFPRHostStore();
      Function.End();
      Function.End();
      return;
    }
    EmitFPR128StoreValue(Function, IR, Op->Value, "FPR StoreMem");
    EmitGuestMemoryVectorStore(*this, IROp->Size);
    return;
  }
  case IR::IROps::OP_LOADMEMTSO: {
    const auto* Op = IR.GetOp<IR::IROp_LoadMemTSO>(CodeNode);
    Require(Op->Class == IR::RegClass::FPR, "Wasm64 vector LoadMemTSO requires FPR class");
    const uint32_t AccessBytes = FPRAccessBytes(IROp->Size, "FPR LoadMemTSO");
    Require(AccessBytes <= sizeof(uint64_t), "Wasm64 FPR TSO loads support only scalar i8/i16/i32/i64");
    uint32_t FlatDisp = 0;
    if (TryExtractFlatConstOffset(*this, Op->Offset, Op->OffsetType, Op->OffsetScale, FlatDisp)) {
      EmitValue(Function, IR, Op->Addr, GuestEntry);
      EmitGuestMemoryVectorLoad(*this, IROp->Size, FlatDisp);
      Function.LocalSet(VectorDestinationLocal(CodeNode));
      return;
    }
    EmitMemoryAddress(Function, IR, Op->Addr, Op->Offset, Op->OffsetType, Op->OffsetScale, GuestEntry);
    EmitGuestMemoryVectorLoad(*this, IROp->Size);
    Function.LocalSet(VectorDestinationLocal(CodeNode));
    return;
  }
  case IR::IROps::OP_STOREMEMTSO: {
    const auto* Op = IR.GetOp<IR::IROp_StoreMemTSO>(CodeNode);
    Require(Op->Class == IR::RegClass::FPR, "Wasm64 vector StoreMemTSO requires FPR class");
    const uint32_t AccessBytes = FPRAccessBytes(IROp->Size, "FPR StoreMemTSO");
    Require(AccessBytes <= sizeof(uint64_t), "Wasm64 FPR TSO stores support only scalar i8/i16/i32/i64");
    uint32_t FlatDisp = 0;
    if (TryExtractFlatConstOffset(*this, Op->Offset, Op->OffsetType, Op->OffsetScale, FlatDisp)) {
      EmitValue(Function, IR, Op->Addr, GuestEntry);
      EmitFPR128StoreValue(Function, IR, Op->Value, "FPR StoreMemTSO");
      EmitGuestMemoryVectorStore(*this, IROp->Size, FlatDisp);
      return;
    }
    EmitMemoryAddress(Function, IR, Op->Addr, Op->Offset, Op->OffsetType, Op->OffsetScale, GuestEntry);
    EmitFPR128StoreValue(Function, IR, Op->Value, "FPR StoreMemTSO");
    EmitGuestMemoryVectorStore(*this, IROp->Size);
    return;
  }
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
