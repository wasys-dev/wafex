// SPDX-License-Identifier: MIT

#include "IRCompiler.h"
#include "FEXWasm/GuestMemoryCache.h"

#include <algorithm>
#include <optional>

namespace FEXCore::CPU::Wasm64 {

uint32_t ScalarSize(IR::OpSize Size) {
  switch (Size) {
  case IR::OpSize::i8Bit: return 1;
  case IR::OpSize::i16Bit: return 2;
  case IR::OpSize::i32Bit: return 4;
  case IR::OpSize::i64Bit: return 8;
  default: Require(false, "Wasm64 only supports scalar IR sizes i8/i16/i32/i64"); return 0;
  }
}

void EmitContextLoad(CodeEmitter::FunctionEmitter& Function, uint32_t Offset, IR::OpSize Size) {
  switch (Size) {
  case IR::OpSize::i8Bit: Require(Function.I64Load8U(Offset), "Wasm64 could not encode an i8 context load"); break;
  case IR::OpSize::i16Bit: Require(Function.I64Load16U(Offset), "Wasm64 could not encode an i16 context load"); break;
  case IR::OpSize::i32Bit: Require(Function.I64Load32U(Offset), "Wasm64 could not encode an i32 context load"); break;
  case IR::OpSize::i64Bit: Require(Function.I64Load(Offset), "Wasm64 could not encode an i64 context load"); break;
  default: Require(false, "Wasm64 only supports scalar context loads");
  }
}

void EmitContextStore(CodeEmitter::FunctionEmitter& Function, uint32_t Offset, IR::OpSize Size) {
  switch (Size) {
  case IR::OpSize::i8Bit: Require(Function.I64Store8(Offset), "Wasm64 could not encode an i8 context store"); break;
  case IR::OpSize::i16Bit: Require(Function.I64Store16(Offset), "Wasm64 could not encode an i16 context store"); break;
  case IR::OpSize::i32Bit: Require(Function.I64Store32(Offset), "Wasm64 could not encode an i32 context store"); break;
  case IR::OpSize::i64Bit: Require(Function.I64Store(Offset), "Wasm64 could not encode an i64 context store"); break;
  default: Require(false, "Wasm64 only supports scalar context stores");
  }
}

void ValidateContextAccess(uint32_t Offset, IR::OpSize Size) {
  const uint32_t Bytes = ScalarSize(Size);
  Require(Offset <= sizeof(FEXCore::Core::CPUState) && Bytes <= sizeof(FEXCore::Core::CPUState) - Offset,
          "Wasm64 context access is outside CPUState (offset={}, size={})", Offset, Bytes);
  constexpr uint32_t GPRBegin = offsetof(FEXCore::Core::CPUState, gregs[0]);
  constexpr uint32_t GPREnd = offsetof(FEXCore::Core::CPUState, gregs[16]);
  constexpr uint32_t XMMBegin = offsetof(FEXCore::Core::CPUState, xmm.avx.data[0]);
  constexpr uint32_t XMMEnd = offsetof(FEXCore::Core::CPUState, xmm.avx.data[16]);
  const uint64_t AccessEnd = static_cast<uint64_t>(Offset) + Bytes;
  Require(AccessEnd <= GPRBegin || Offset >= GPREnd,
          "Wasm64 context access overlaps GPRs materialized in fixed locals (offset={}, size={})", Offset, Bytes);
  Require(AccessEnd <= XMMBegin || Offset >= XMMEnd, "Wasm64 context access overlaps XMM state materialized in fixed locals (offset={}, size={})",
          Offset, Bytes);
}

bool ContextAccessOverlapsRawFlags(uint32_t Offset, uint32_t Bytes) {
  const uint64_t AccessEnd = static_cast<uint64_t>(Offset) + Bytes;
  constexpr uint32_t PFBegin = offsetof(FEXCore::Core::CPUState, pf_raw);
  constexpr uint32_t AFEnd = offsetof(FEXCore::Core::CPUState, af_raw) + sizeof(FEXCore::Core::CPUState::af_raw);
  return Offset < AFEnd && AccessEnd > PFBegin;
}

void EmitFlushContextRawFlags(CodeEmitter::FunctionEmitter& Function) {
  Function.LocalGet(WasmStateParameter);
  Function.LocalGet(WasmFixedRegisterLocalBase + GuestPFRegister);
  Require(Function.I64Store32(offsetof(FEXCore::Core::CpuStateFrame, State.pf_raw)), "Wasm64 could not flush fixed PF state");
  Function.LocalGet(WasmStateParameter);
  Function.LocalGet(WasmFixedRegisterLocalBase + GuestAFRegister);
  Require(Function.I64Store32(offsetof(FEXCore::Core::CpuStateFrame, State.af_raw)), "Wasm64 could not flush fixed AF state");
}

void EmitReloadContextRawFlags(CodeEmitter::FunctionEmitter& Function) {
  Function.LocalGet(WasmStateParameter);
  Require(Function.I64Load32U(offsetof(FEXCore::Core::CpuStateFrame, State.pf_raw)), "Wasm64 could not reload fixed PF state");
  Function.LocalSet(WasmFixedRegisterLocalBase + GuestPFRegister);
  Function.LocalGet(WasmStateParameter);
  Require(Function.I64Load32U(offsetof(FEXCore::Core::CpuStateFrame, State.af_raw)), "Wasm64 could not reload fixed AF state");
  Function.LocalSet(WasmFixedRegisterLocalBase + GuestAFRegister);
}

uint32_t MemoryAlignmentLog2(IR::OpSize Align, IR::OpSize AccessSize) {
  const uint32_t AccessBytes = ScalarSize(AccessSize);
  if (Align == IR::OpSize::iUnsized || Align == IR::OpSize::iInvalid || Align == IR::OpSize::f80Bit) {
    // x87 stores use iInvalid for unknown alignment. Split 80-bit operations
    // also retain their original width here. Neither supplies an alignment
    // guarantee for the actual scalar access.
    return 0;
  }

  const uint32_t AlignmentBytes = static_cast<uint8_t>(Align);
  Require(AlignmentBytes != 0 && std::has_single_bit(AlignmentBytes), "Wasm64 memory access has invalid alignment");
  const uint32_t RequestedAlignLog2 = std::countr_zero(AlignmentBytes);
  const uint32_t NaturalAlignLog2 = std::countr_zero(AccessBytes);
  return RequestedAlignLog2 > NaturalAlignLog2 ? NaturalAlignLog2 : RequestedAlignLog2;
}

uint32_t MemoryVectorAccessBytes(IR::OpSize Size) {
  switch (Size) {
  case IR::OpSize::i8Bit: return 1;
  case IR::OpSize::i16Bit: return 2;
  case IR::OpSize::i32Bit: return 4;
  case IR::OpSize::i64Bit: return 8;
  case IR::OpSize::i128Bit: return 16;
  default: Require(false, "Wasm64 FPR memory load has unsupported width {}", static_cast<uint8_t>(Size)); return 0;
  }
}

std::optional<uint32_t> MemoryLoadDestinationLocal(IR::Ref CodeNode, IR::RegClass Class) {
  const IR::PhysicalRegister Destination{CodeNode};
  if (Destination.IsInvalid()) {
    Require(CodeNode->GetUses() == 0, "Wasm64 guest load has an unallocated result with {} live uses", CodeNode->GetUses());
    return std::nullopt;
  }

  if (Class == IR::RegClass::GPR) {
    Require(Destination.AsRegClass() == IR::RegClass::GPR || Destination.AsRegClass() == IR::RegClass::GPRFixed,
            "Wasm64 scalar guest load destination is not a GPR");
  } else if (Class == IR::RegClass::FPR) {
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed,
            "Wasm64 vector guest load destination is not an FPR");
  } else {
    Require(false, "Wasm64 guest load has unsupported register class {}", static_cast<uint8_t>(Class));
  }
  return LocalForRegister(Destination);
}

void EmitMemoryAddress(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Addr,
                       IR::OrderedNodeWrapper Offset, IR::MemOffsetType OffsetType, uint8_t OffsetScale, uint64_t GuestEntry) {
  bool Is32BitBase = false;
  if (!Addr.IsImmediate()) {
    const auto* AddressHeader = IR.GetOp<IR::IROp_Header>(Addr);
    Require(AddressHeader->Size == IR::OpSize::i32Bit || AddressHeader->Size == IR::OpSize::i64Bit, "Wasm64 memory address base must be an "
                                                                                                    "i32 or i64 GPR value");
    Is32BitBase = AddressHeader->Size == IR::OpSize::i32Bit;
  }
  EmitValue(Function, IR, Addr, GuestEntry);
  if (Is32BitBase) {
    NormalizeIntegerTop(Function, IR::OpSize::i32Bit);
  }
  if (Offset.IsInvalid()) {
    return;
  }

  Require(OffsetScale != 0, "Wasm64 memory address offset scale must be nonzero");
  if (!Offset.IsImmediate()) {
    const auto* OffsetHeader = IR.GetOp<IR::IROp_Header>(Offset);
    Require(OffsetHeader->Size == IR::OpSize::i32Bit || OffsetHeader->Size == IR::OpSize::i64Bit, "Wasm64 memory address offset must be an "
                                                                                                  "i32 or i64 GPR value");
    uint64_t ConstOffset = 0;
    bool IsConstOffset = false;
    if (OffsetHeader->Op == IR::IROps::OP_INLINECONSTANT) {
      ConstOffset = IR.GetOp<IR::IROp_InlineConstant>(Offset)->Constant;
      IsConstOffset = true;
    } else if (OffsetHeader->Op == IR::IROps::OP_CONSTANT) {
      ConstOffset = IR.GetOp<IR::IROp_Constant>(Offset)->Constant;
      IsConstOffset = true;
    }
    if (IsConstOffset) {
      uint64_t Extended = ConstOffset;
      switch (OffsetType) {
      case IR::MemOffsetType::SXTX: break;
      case IR::MemOffsetType::UXTW: Extended = static_cast<uint32_t>(ConstOffset); break;
      case IR::MemOffsetType::SXTW: Extended = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(ConstOffset))); break;
      default: ERROR_AND_DIE_FMT("Wasm64 memory address has an unknown offset extension");
      }
      const uint64_t Scaled = Extended * static_cast<uint64_t>(OffsetScale);
      if (Scaled != 0) {
        Function.I64Const(std::bit_cast<int64_t>(Scaled));
        Function.I64Add();
        if (Is32BitBase) {
          NormalizeIntegerTop(Function, IR::OpSize::i32Bit);
        }
      }
      return;
    }
  }

  EmitValue(Function, IR, Offset, GuestEntry);
  switch (OffsetType) {
  case IR::MemOffsetType::SXTX: break;
  case IR::MemOffsetType::UXTW:
    Function.I32WrapI64();
    Function.I64ExtendI32U();
    break;
  case IR::MemOffsetType::SXTW:
    Function.I64Const(32);
    Function.I64Shl();
    Function.I64Const(32);
    Function.I64ShrS();
    break;
  default: ERROR_AND_DIE_FMT("Wasm64 memory address has an unknown offset extension");
  }

  if (OffsetScale != 1) {
    if (std::has_single_bit(OffsetScale)) {
      Function.I64Const(std::countr_zero(OffsetScale));
      Function.I64Shl();
    } else {
      Function.I64Const(OffsetScale);
      Function.I64Mul();
    }
  }
  Function.I64Add();
  if (Is32BitBase) {
    NormalizeIntegerTop(Function, IR::OpSize::i32Bit);
  }
}


void LoweringContext::Op_LoadContext(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const auto* Load = IR.GetOp<IR::IROp_LoadContext>(CodeNode);
  Require(Load->Class == IR::RegClass::GPR, "Wasm64 only lowers GPR context loads");
  ValidateContextAccess(Load->Offset, IROp->Size);
  if (ContextAccessOverlapsRawFlags(Load->Offset, ScalarSize(IROp->Size))) {
    EmitFlushContextRawFlags(Function);
  }
  Function.LocalGet(WasmStateParameter);
  EmitContextLoad(Function, Load->Offset, IROp->Size);
  const IR::PhysicalRegister Destination(CodeNode);
  Require(!Destination.IsInvalid(), "Wasm64 LoadContext has an invalid destination register");
  Function.LocalSet(LocalForRegister(Destination));
  return;
}

void LoweringContext::Op_StoreContext(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const auto* Store = IR.GetOp<IR::IROp_StoreContext>(CodeNode);
  Require(Store->Class == IR::RegClass::GPR, "Wasm64 only lowers GPR context stores");
  ValidateContextAccess(Store->Offset, IROp->Size);
  const bool OverlapsRawFlags = ContextAccessOverlapsRawFlags(Store->Offset, ScalarSize(IROp->Size));
  if (OverlapsRawFlags) {
    EmitFlushContextRawFlags(Function);
  }
  Function.LocalGet(WasmStateParameter);
  EmitValue(Function, IR, Store->Value, GuestEntry);
  EmitContextStore(Function, Store->Offset, IROp->Size);
  constexpr uint32_t RipOffset = offsetof(FEXCore::Core::CPUState, rip);
  if (Store->Offset == RipOffset && IROp->Size == IR::OpSize::i64Bit) {
    uint64_t ConstRIP = 0;
    if (TryGetIntegerConstant(IR, Store->Value, ConstRIP)) {
      LastConstantRIP = ConstRIP;
    } else {
      LastConstantRIP.reset();
    }
  } else if (Store->Offset < RipOffset + sizeof(uint64_t) && Store->Offset + ScalarSize(IROp->Size) > RipOffset) {
    LastConstantRIP.reset();
  }
  if (OverlapsRawFlags) {
    EmitReloadContextRawFlags(Function);
  }
  return;
}

void LoweringContext::Op_FormContextAddress(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const auto* Op = IR.GetOp<IR::IROp_FormContextAddress>(CodeNode);
  Require(IROp->Size == IR::OpSize::i64Bit, "Wasm64 FormContextAddress requires an i64 result");
  Require(Op->Stride != 0 && std::has_single_bit(Op->Stride), "Wasm64 FormContextAddress stride must be a positive power of two");

  Require(!Op->Index.IsInvalid(), "Wasm64 FormContextAddress received an invalid index");
  if (!Op->Index.IsImmediate()) {
    const auto* IndexHeader = IR.GetOp<IR::IROp_Header>(Op->Index);
    Require(IndexHeader->Size == IR::OpSize::i32Bit || IndexHeader->Size == IR::OpSize::i64Bit,
            "Wasm64 FormContextAddress index must be i32/i64 (got {})", static_cast<uint8_t>(IndexHeader->Size));
  }

  const bool IsInlineGPRValue = !Op->Index.IsImmediate() && (IR.GetOp<IR::IROp_Header>(Op->Index)->Op == IR::IROps::OP_INLINECONSTANT ||
                                                             IR.GetOp<IR::IROp_Header>(Op->Index)->Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET);
  if (!IsInlineGPRValue) {
    const IR::PhysicalRegister IndexRegister =
      Op->Index.IsImmediate() ? IR::PhysicalRegister(Op->Index) : IR::PhysicalRegister(IR.GetNode(Op->Index));
    Require(IndexRegister.AsRegClass() == IR::RegClass::GPR || IndexRegister.AsRegClass() == IR::RegClass::GPRFixed, "Wasm64 "
                                                                                                                     "FormContextAddress "
                                                                                                                     "index must be a GPR");
  }

  const IR::PhysicalRegister Destination(CodeNode);
  Require(!Destination.IsInvalid(), "Wasm64 FormContextAddress has an invalid destination register");
  Require(Destination.AsRegClass() == IR::RegClass::GPR || Destination.AsRegClass() == IR::RegClass::GPRFixed, "Wasm64 FormContextAddress "
                                                                                                               "result must be a GPR");

  // The Wasm state parameter is a CpuStateFrame pointer, and State is at
  // offset zero just like the native backend's STATE base register.
  static_assert(offsetof(FEXCore::Core::CpuStateFrame, State) == 0);
  Function.LocalGet(WasmStateParameter);
  EmitValue(Function, IR, Op->Index, GuestEntry);
  if (!Op->Index.IsImmediate() && IR.GetOp<IR::IROp_Header>(Op->Index)->Size == IR::OpSize::i32Bit) {
    Function.I32WrapI64();
    Function.I64ExtendI32U();
  }

  if (Op->Stride != 1) {
    Function.I64Const(std::countr_zero(Op->Stride));
    Function.I64Shl();
  }
  Function.I64Add();
  Function.LocalSet(LocalForRegister(Destination));
}

// Track only page-sized signed displacements. Bounding the scan also
// bounds the sum of all adjustments well within int32_t.
std::optional<int32_t> ReadSpanDisplacement(const IR::IRListView& IR, IR::OrderedNodeWrapper Value) {
  if (Value.IsInvalid() || Value.IsImmediate()) {
    return std::nullopt;
  }
  const auto* Header = IR.GetOp<IR::IROp_Header>(Value);
  if (Header->Op != IR::OP_INLINECONSTANT || Header->Size != IR::OpSize::i64Bit) {
    return std::nullopt;
  }
  const int64_t Offset = std::bit_cast<int64_t>(IR.GetOp<IR::IROp_InlineConstant>(Value)->Constant);
  constexpr int64_t Page = WasmMemoryPageSize;
  if (Offset < -Page || Offset > Page) {
    return std::nullopt;
  }
  return static_cast<int32_t>(Offset);
}

// Find a run of loads relative to one register at the first load. The
// allocated IR may use a temporary for each field and advance the base
// between reads. Only 64-bit constant additions preserve a known address.
static void BeginReadSpan(LoweringContext& Context, IR::Ref First, IR::OrderedNodeWrapper Addr) {
  const auto& IR = Context.IR;
  auto& Span = Context.Span;
  IR::PhysicalRegister Base {Addr};
  auto Derived = IR::PhysicalRegister::Invalid();
  int32_t BaseOffset = 0;
  int32_t DerivedOffset = 0;
  uint32_t Count = 0;
  int32_t Low = 0;
  int32_t High = 0;

  auto AddressAdd = [&](IR::Ref Node, const IR::IROp_Header* Op) -> const IR::IROp_Add* {
    if (Op->Op != IR::OP_ADD || Op->Size != IR::OpSize::i64Bit) {
      return nullptr;
    }
    const auto* Add = IR.GetOp<IR::IROp_Add>(Node);
    return Add->Src1.IsImmediate() ? Add : nullptr;
  };

  // Recover the original base only when its value is still available.
  // BeginBlock always precedes the first instruction of an IR block.
  auto Prev = IR.at(First);
  --Prev;
  if (Prev != IR.end()) {
    const auto [Node, Op] = *Prev;
    if (const auto* Add = AddressAdd(Node, Op); Add && IR::PhysicalRegister {Node} == Base &&
        IR::PhysicalRegister {Add->Src1} != Base) {
      if (const auto Offset = ReadSpanDisplacement(IR, Add->Src2)) {
        Derived = Base;
        DerivedOffset = *Offset;
        Base = IR::PhysicalRegister {Add->Src1};
      }
    }
  }

  auto FieldOffset = [&](const auto* Load) -> std::optional<int32_t> {
    if (Load->Class != IR::RegClass::GPR || !Load->Addr.IsImmediate()) {
      return std::nullopt;
    }
    const IR::PhysicalRegister Source {Load->Addr};
    if (Source != Base && (Derived.IsInvalid() || Source != Derived)) {
      return std::nullopt;
    }
    const int32_t Delta = Source == Base ? BaseOffset : DerivedOffset;
    if (Load->Offset.IsInvalid()) {
      return Delta;
    }
    if (Load->OffsetScale == 1 && Load->OffsetType == IR::MemOffsetType::SXTX) {
      if (auto Offset = ReadSpanDisplacement(IR, Load->Offset)) {
        return Delta + *Offset;
      }
    }
    return std::nullopt;
  };

  // Only local arithmetic and markers may intervene. No other memory
  // operation, call, branch or suspension of the JIT read lock is allowed.
  auto It = IR.at(First);
  for (unsigned Steps = 0; Steps < 48 && It != IR.end() && Count < Span.Offsets.size(); ++Steps, ++It) {
    const auto [Node, Op] = *It;
    if (Op->Op == IR::OP_GUESTOPCODE || Op->Op == IR::OP_INLINECONSTANT || Op->Op == IR::OP_INVALIDATEFLAGS) {
      continue;
    }
    const IR::PhysicalRegister Dest {Node};
    if (Op->Op == IR::OP_ADD || Op->Op == IR::OP_SUB || Op->Op == IR::OP_XOR || Op->Op == IR::OP_AND || Op->Op == IR::OP_OR) {
      Derived = IR::PhysicalRegister::Invalid();
      if (const auto* Add = AddressAdd(Node, Op); Add && IR::PhysicalRegister {Add->Src1} == Base) {
        if (const auto Offset = ReadSpanDisplacement(IR, Add->Src2)) {
          if (Dest == Base) {
            BaseOffset += *Offset;
          } else {
            Derived = Dest;
            DerivedOffset = BaseOffset + *Offset;
          }
          continue;
        }
      }
      if (Dest == Base) {
        break;
      }
      continue;
    }

    std::optional<int32_t> Offset;
    if (Op->Op == IR::OP_WASMLOADMEM) {
      Offset = FieldOffset(IR.GetOp<IR::IROp_WasmLoadMem>(Node));
    } else if (Op->Op == IR::OP_WASMLOADMEMTSO) {
      Offset = FieldOffset(IR.GetOp<IR::IROp_WasmLoadMemTSO>(Node));
    }
    if (!Offset || Dest.IsInvalid()) {
      break;
    }
    const int32_t End = *Offset + static_cast<int32_t>(ScalarSize(Op->Size));
    const int32_t NewLow = Count ? std::min(Low, *Offset) : *Offset;
    const int32_t NewHigh = Count ? std::max(High, End) : End;
    if (static_cast<uint32_t>(NewHigh - NewLow) > WasmMemoryPageSize) {
      break;
    }
    Low = NewLow;
    High = NewHigh;
    Span.Offsets[Count++] = *Offset;
    // A load may reuse its own address register for the result.
    Derived = IR::PhysicalRegister::Invalid();
    if (Dest == Base) {
      break;
    }
  }
  // Amortize the span probe and the per-field slow arms.
  if (Count < 3) {
    return;
  }
  Span.Next = 0;
  Span.Count = Count;
  for (uint32_t I = 0; I < Count; ++I) {
    Span.Offsets[I] -= Low;
  }
  // Guard the union of the fields, but leave each load in program order.
  auto& Fn = Context.Function;
  Fn.LocalGet(LocalForRegister(Base));
  if (Low) {
    Fn.I64Const(Low);
    Fn.I64Add();
  }
  Fn.I64Const(WasmMemoryPageSize - static_cast<uint32_t>(High - Low));
  Require(Context.HasHoistedPageCache, "Wasm64 read span requires hoisted PageCache locals");
  Fn.LocalGet(WasmPageCacheLocal);
  Fn.LocalGet(WasmMemorySeqReadTagLocal);
  Context.FastMem->EmitCall(Fn, WasmFastMemKind::ProbeReadSpan, 0);
  Fn.LocalSet(WasmMemFastPtrLocal);
}

static void EmitSpanLoad(CodeEmitter::FunctionEmitter& Fn, uint32_t Offset, IR::OpSize Size) {
  Fn.LocalGet(WasmMemFastPtrLocal);
  switch (ScalarSize(Size)) {
  case 1: Require(Fn.I64Load8U(Offset, 0), "Wasm64 span load8"); break;
  case 2: Require(Fn.I64Load16U(Offset, 0), "Wasm64 span load16"); break;
  case 4: Require(Fn.I64Load32U(Offset, 0), "Wasm64 span load32"); break;
  case 8: Require(Fn.I64Load(Offset, 0), "Wasm64 span load64"); break;
  }
}

void LoweringContext::Op_LoadMem(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const bool IsTSO = IROp->Op == IR::IROps::OP_LOADMEMTSO || IROp->Op == IR::IROps::OP_WASMLOADMEMTSO;
  IR::RegClass Class = IR::RegClass::GPR;
  IR::OrderedNodeWrapper Addr;
  IR::OrderedNodeWrapper Offset;
  IR::MemOffsetType OffsetType = IR::MemOffsetType::SXTX;
  uint8_t OffsetScale = 1;
  switch (IROp->Op) {
  case IR::IROps::OP_LOADMEM: {
    const auto* Load = IR.GetOp<IR::IROp_LoadMem>(CodeNode);
    Class = Load->Class;
    Addr = Load->Addr;
    Offset = Load->Offset;
    OffsetType = Load->OffsetType;
    OffsetScale = Load->OffsetScale;
    break;
  }
  case IR::IROps::OP_LOADMEMTSO: {
    const auto* Load = IR.GetOp<IR::IROp_LoadMemTSO>(CodeNode);
    Class = Load->Class;
    Addr = Load->Addr;
    Offset = Load->Offset;
    OffsetType = Load->OffsetType;
    OffsetScale = Load->OffsetScale;
    break;
  }
  case IR::IROps::OP_WASMLOADMEM: {
    const auto* Load = IR.GetOp<IR::IROp_WasmLoadMem>(CodeNode);
    Class = Load->Class;
    Addr = Load->Addr;
    Offset = Load->Offset;
    OffsetType = Load->OffsetType;
    OffsetScale = Load->OffsetScale;
    break;
  }
  case IR::IROps::OP_WASMLOADMEMTSO: {
    const auto* Load = IR.GetOp<IR::IROp_WasmLoadMemTSO>(CodeNode);
    Class = Load->Class;
    Addr = Load->Addr;
    Offset = Load->Offset;
    OffsetType = Load->OffsetType;
    OffsetScale = Load->OffsetScale;
    break;
  }
  default: Require(false, "Wasm64 Op_LoadMem received unexpected opcode {}", IR::GetName(IROp->Op));
  }
  Require(Class == IR::RegClass::GPR || Class == IR::RegClass::FPR, "Wasm64 guest load supports only GPR and FPR register classes");
  const std::optional<uint32_t> Destination = MemoryLoadDestinationLocal(CodeNode, Class);
  if (Span.Next == Span.Count && FastMem && Addr.IsImmediate() &&
      Class == IR::RegClass::GPR && Destination && (IROp->Op == IR::OP_WASMLOADMEM || IROp->Op == IR::OP_WASMLOADMEMTSO)) {
    if (GuestAddressSize == IR::OpSize::i64Bit) {
      BeginReadSpan(*this, CodeNode, Addr);
    } else if (IROp->Size == IR::OpSize::i8Bit || IROp->Size == IR::OpSize::i16Bit || IROp->Size == IR::OpSize::i32Bit) {
      BeginFlatSpan(*this, CodeNode);
    }
  }
  if (Span.Next < Span.Count) {
    Require(!Span.NextIsStore() && Class == IR::RegClass::GPR && Destination.has_value(), "Wasm64 span lost its scalar load");
    // Keep loads at their original RIP. A zero result stays zero throughout
    // the group, even if a miss callback refills the cache or remaps a page.
    Function.LocalGet(WasmMemFastPtrLocal);
    Function.I64Eqz();
    Function.If();
    EmitMemoryAddress(Function, IR, Addr, Offset, OffsetType, OffsetScale, GuestEntry);
    EmitGuestMemoryLoad(*this, IROp->Size);
    Function.LocalSet(*Destination);
    Function.Else();
    EmitSpanLoad(Function, Span.Offsets[Span.Next++], IROp->Size);
    Function.LocalSet(*Destination);
    Function.End();
    return;
  }
  EmitMemoryAddress(Function, IR, Addr, Offset, OffsetType, OffsetScale, GuestEntry);
  if (Class == IR::RegClass::GPR) {
    EmitGuestMemoryLoad(*this, IROp->Size);
    if (Destination) {
      Function.LocalSet(*Destination);
    } else {
      Function.Drop();
    }
  } else {
    const uint32_t AccessBytes = MemoryVectorAccessBytes(IROp->Size);
    Require(!IsTSO || AccessBytes <= sizeof(uint64_t), "Wasm64 FPR TSO loads support only scalar i8/i16/i32/i64");
    EmitGuestMemoryVectorLoad(*this, IROp->Size);
    if (Destination) {
      Function.LocalSet(*Destination);
    } else {
      Function.Drop();
    }
  }
  return;
}

void LoweringContext::Op_StoreMem(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const bool IsTSO = IROp->Op == IR::IROps::OP_STOREMEMTSO;
  IR::RegClass Class;
  IR::OrderedNodeWrapper Value;
  IR::OrderedNodeWrapper Addr;
  IR::OrderedNodeWrapper Offset;
  IR::MemOffsetType OffsetType;
  uint8_t OffsetScale;
  if (IsTSO) {
    const auto* Store = IR.GetOp<IR::IROp_StoreMemTSO>(CodeNode);
    Class = Store->Class;
    Value = Store->Value;
    Addr = Store->Addr;
    Offset = Store->Offset;
    OffsetType = Store->OffsetType;
    OffsetScale = Store->OffsetScale;
  } else {
    const auto* Store = IR.GetOp<IR::IROp_StoreMem>(CodeNode);
    Class = Store->Class;
    Value = Store->Value;
    Addr = Store->Addr;
    Offset = Store->Offset;
    OffsetType = Store->OffsetType;
    OffsetScale = Store->OffsetScale;
  }
  Require(Class == IR::RegClass::GPR, "Wasm64 only lowers scalar GPR memory stores");
  const bool InSpan = Span.Next < Span.Count;
  if (InSpan) {
    Require(Span.NextIsStore(), "Wasm64 Flat32 span lost its scalar store");
    Function.LocalGet(WasmMemFastPtrLocal);
    Function.I64Eqz();
    Function.If();
  }
  EmitMemoryAddress(Function, IR, Addr, Offset, OffsetType, OffsetScale, GuestEntry);
  EmitValue(Function, IR, Value, GuestEntry);
  EmitGuestMemoryStore(*this, IROp->Size);
  if (InSpan) {
    Function.Else();
    Function.LocalGet(WasmMemFastValLocal);
    EmitValue(Function, IR, Value, GuestEntry);
    const uint32_t Displacement = Span.Offsets[Span.Next++];
    switch (IROp->Size) {
    case IR::OpSize::i8Bit: Require(Function.I64Store8(Displacement, 0), "Wasm64 Flat32 span store8"); break;
    case IR::OpSize::i16Bit: Require(Function.I64Store16(Displacement, 0), "Wasm64 Flat32 span store16"); break;
    case IR::OpSize::i32Bit: Require(Function.I64Store32(Displacement, 0), "Wasm64 Flat32 span store32"); break;
    default: ERROR_AND_DIE_FMT("Wasm64 Flat32 span has unsupported store size");
    }
    Function.End();
  }
  return;
}

namespace {
  uint32_t StackOutputLocal(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, const char* Description) {
    Require(!Value.IsInvalid(), "Wasm64 stack operation has an invalid {} output", Description);
    const IR::PhysicalRegister Register = Value.IsImmediate() ? IR::PhysicalRegister(Value) : IR::PhysicalRegister(IR.GetNode(Value));
    Require(Register.AsRegClass() == IR::RegClass::GPR || Register.AsRegClass() == IR::RegClass::GPRFixed,
            "Wasm64 stack operation {} output is not a GPR", Description);
    return LocalForRegister(Register);
  }

  void EmitStackPointerAdd(CodeEmitter::FunctionEmitter& Function, uint32_t Increment) {
    Function.I64Const(Increment);
    Function.I64Add();
  }
} // namespace

void LoweringContext::Op_Stack(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_PUSH: {
    const auto* Push = IR.GetOp<IR::IROp_Push>(CodeNode);
    const uint32_t ValueBytes = ScalarSize(Push->ValueSize);
    (void)RequireIntegerBitWidth(IROp->Size); // Push HeaderSize carries the address mode width.

    // Value may alias Addr (for example PUSH RSP), and the result aliases Addr.
    // Save both before adjusting the pointer or writing the result register.
    EmitValue(Function, IR, Push->Value, GuestEntry);
    Function.LocalSet(WasmScratchLocal0);
    EmitValue(Function, IR, Push->Addr, GuestEntry);
    Function.LocalSet(WasmScratchLocal1);

    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(ValueBytes);
    Function.I64Sub();
    NormalizeIntegerTop(Function, IROp->Size);
    Function.LocalTee(WasmScratchLocal2);

    Function.LocalGet(WasmScratchLocal0);
    EmitGuestMemoryStore(*this, Push->ValueSize);

    Function.LocalGet(WasmScratchLocal2);
    const IR::PhysicalRegister Destination(CodeNode);
    Require(!Destination.IsInvalid(), "Wasm64 push has an invalid destination register");
    Function.LocalSet(LocalForRegister(Destination));
    return;
  }
  case IR::IROps::OP_PUSHTWO: {
    const auto* Push = IR.GetOp<IR::IROp_PushTwo>(CodeNode);
    const uint32_t ValueBytes = ScalarSize(Push->ValueSize);
    // IROp_PushTwo has no DestSize in IR.json, so IROp->Size is uninitialized;
    // use the active guest address width (64-bit or compat32).
    const IR::OpSize AddrSize = GuestAddressSize;
    (void)RequireIntegerBitWidth(AddrSize);

    // Post-RA fusion keeps the newer push in Value1 and the earlier push in
    // Value2. Preserve both values before updating their shared stack pointer.
    EmitValue(Function, IR, Push->Value1, GuestEntry);
    Function.LocalSet(WasmScratchLocal0);
    EmitValue(Function, IR, Push->Value2, GuestEntry);
    Function.LocalSet(WasmScratchLocal1);
    EmitValue(Function, IR, Push->Addr, GuestEntry);
    Function.LocalSet(WasmScratchLocal2);

    Function.LocalGet(WasmScratchLocal2);
    Function.I64Const(2 * ValueBytes);
    Function.I64Sub();
    NormalizeIntegerTop(Function, AddrSize);
    Function.LocalTee(WasmArithmeticResultLocal);

    // The earlier push writes first at the higher address; the later push is
    // then stored at the final stack pointer.
    Function.I64Const(ValueBytes);
    Function.I64Add();
    NormalizeIntegerTop(Function, AddrSize);
    Function.LocalGet(WasmScratchLocal1);
    EmitGuestMemoryStore(*this, Push->ValueSize);

    Function.LocalGet(WasmArithmeticResultLocal);
    Function.LocalGet(WasmScratchLocal0);
    EmitGuestMemoryStore(*this, Push->ValueSize);

    Function.LocalGet(WasmArithmeticResultLocal);
    Function.LocalSet(StackOutputLocal(IR, Push->Addr, "push-two address"));
    return;
  }
  case IR::IROps::OP_POP: {
    const auto* Pop = IR.GetOp<IR::IROp_Pop>(CodeNode);
    const uint32_t ValueBytes = ScalarSize(Pop->Size);
    (void)RequireIntegerBitWidth(IROp->Size);
    const uint32_t AddressLocal = StackOutputLocal(IR, Pop->InoutAddr, "pop address");
    const uint32_t ValueLocal = StackOutputLocal(IR, Pop->OutValue, "pop value");

    EmitValue(Function, IR, Pop->InoutAddr, GuestEntry);
    NormalizeIntegerTop(Function, IROp->Size);
    Function.LocalTee(WasmScratchLocal0);

    EmitGuestMemoryLoad(*this, Pop->Size);
    Function.LocalSet(WasmScratchLocal1);

    // Update AddressLocal before ValueLocal so `pop rsp` (ValueLocal == AddressLocal)
    // leaves the popped value in RSP, matching x86 architectural semantics.
    Function.LocalGet(WasmScratchLocal0);
    EmitStackPointerAdd(Function, ValueBytes);
    NormalizeIntegerTop(Function, IROp->Size);
    Function.LocalSet(AddressLocal);
    Function.LocalGet(WasmScratchLocal1);
    Function.LocalSet(ValueLocal);
    return;
  }
  case IR::IROps::OP_POPTWO: {
    const auto* Pop = IR.GetOp<IR::IROp_PopTwo>(CodeNode);
    const uint32_t ValueBytes = ScalarSize(Pop->Size);
    (void)RequireIntegerBitWidth(IROp->Size);
    const uint32_t AddressLocal = StackOutputLocal(IR, Pop->InoutAddr, "pop-two address");
    const uint32_t Value1Local = StackOutputLocal(IR, Pop->OutValue1, "pop-two first value");
    const uint32_t Value2Local = StackOutputLocal(IR, Pop->OutValue2, "pop-two second value");

    EmitValue(Function, IR, Pop->InoutAddr, GuestEntry);
    NormalizeIntegerTop(Function, IROp->Size);
    Function.LocalTee(WasmScratchLocal0);

    EmitGuestMemoryLoad(*this, Pop->Size);
    Function.LocalSet(WasmScratchLocal1);

    if (Value1Local == AddressLocal) {
      // First pop overwrote RSP, so the second pop reads from the newly loaded RSP.
      Function.LocalGet(WasmScratchLocal1);
      NormalizeIntegerTop(Function, IROp->Size);
      Function.LocalTee(WasmScratchLocal0);
      EmitGuestMemoryLoad(*this, Pop->Size);
      Function.LocalSet(WasmScratchLocal2);

      Function.LocalGet(WasmScratchLocal0);
      EmitStackPointerAdd(Function, ValueBytes);
      NormalizeIntegerTop(Function, IROp->Size);
      Function.LocalSet(AddressLocal);
      Function.LocalGet(WasmScratchLocal2);
      Function.LocalSet(Value2Local);
      return;
    }

    Function.LocalGet(WasmScratchLocal0);
    EmitStackPointerAdd(Function, ValueBytes);
    NormalizeIntegerTop(Function, IROp->Size);
    EmitGuestMemoryLoad(*this, Pop->Size);
    Function.LocalSet(WasmScratchLocal2);

    // Write AddressLocal before Value1Local/Value2Local so `pop reg; pop rsp`
    // and `pop reg; pop reg` preserve exact x86 sequential semantics.
    Function.LocalGet(WasmScratchLocal0);
    EmitStackPointerAdd(Function, 2 * ValueBytes);
    NormalizeIntegerTop(Function, IROp->Size);
    Function.LocalSet(AddressLocal);
    Function.LocalGet(WasmScratchLocal1);
    Function.LocalSet(Value1Local);
    Function.LocalGet(WasmScratchLocal2);
    Function.LocalSet(Value2Local);
    return;
  }
  default: EmitUnsupported(IROp); return;
  }
}

} // namespace FEXCore::CPU::Wasm64
