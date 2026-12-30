// SPDX-License-Identifier: MIT

#include "IRCompiler.h"
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestMemoryCache.h"

#include <algorithm>
#include <optional>

#include "PureStoreSpanProbe.h"

namespace FEXCore::CPU::Wasm64 {

#if defined(WAFEX_H3_AFFINE_READ) && defined(WAFEX_SNAPSHOT_COMPILER)
static thread_local uint64_t H3AffineAttempts = 0, H3AffineAccepted = 0;
uint64_t GetH3AffineReadCount(bool Accepted, bool Reset) {
  auto& Count = Accepted ? H3AffineAccepted : H3AffineAttempts;
  const uint64_t Result = Count;
  if (Reset) Count = 0;
  return Result;
}
#endif

#if defined(WAFEX_H3_NEARBY_PAIR) && defined(WAFEX_SNAPSHOT_COMPILER)
// CI trace: 42 u64 words per pair. Header: stop, last op, steps, memory
// count, outcome, stream0 base/index/shift/low/high/count, stream1 count,
// current guest RIP, start-gate mask. Each of the two 14-word load records:
// op, size, class, offset type, scale, base descriptor/value, offset
// descriptor/value, state, resolved base/index/shift/displacement.
// Operand descriptors: 0 absent, 1<<56 | class<<32 | reg, or
// 2<<56 | op for an IR node. Values are constants only for constant nodes.
static constexpr size_t H3TraceWords = 42;
static constexpr size_t H3TraceCapacity = 64;
static thread_local bool H3TraceEnabled = false;
static thread_local uint64_t H3TracePC = 0, H3TraceDropped = 0;
static thread_local size_t H3TraceCount = 0;
static thread_local std::array<std::array<uint64_t, H3TraceWords>, H3TraceCapacity> H3TraceRecords {};

uint64_t H3SpanTraceControl(uint32_t Op, uint64_t Arg) {
  switch (Op) {
  case 22:
    if (Arg == 1) {
      H3TraceCount = 0;
      H3TraceDropped = 0;
      H3TraceEnabled = true;
    } else if (Arg == 0) {
      H3TraceEnabled = false;
    }
    return H3TraceEnabled;
  case 23: return H3TraceCount;
  case 24: {
    const uint64_t Index = Arg >> 8, Word = Arg & 255;
    return Index < H3TraceCount && Word < H3TraceWords ? H3TraceRecords[Index][Word] : UINT64_MAX;
  }
  case 25: H3TracePC = Arg; return H3TracePC; // zero means any emitter RIP
  case 26: return H3TraceDropped;
  case 27: return 0x48535001ULL; // trace schema version
  default: return 0;
  }
}
bool H3SpanTraceActive() { return H3TraceEnabled; }

struct H3SpanTraceHandle {
  uint64_t* Words = nullptr;
  IR::Ref First = nullptr, Second = nullptr;
};

static H3SpanTraceHandle H3SpanTraceBegin(LoweringContext& Context, IR::Ref First) {
  if (!H3TraceEnabled || (H3TracePC && Context.CurrentGuestRIP != H3TracePC)) return {};
  const auto& IR = Context.IR;
  std::array<uint64_t, H3TraceWords> Words {};
  auto Operand = [&](IR::OrderedNodeWrapper W, uint64_t& Value) -> uint64_t {
    Value = 0;
    if (W.IsInvalid()) return 0;
    if (W.IsImmediate()) {
      const IR::PhysicalRegister R {W};
      return (uint64_t{1} << 56) | (uint64_t{static_cast<uint32_t>(R.AsRegClass())} << 32) | R.Reg;
    }
    if (!W.IsPointer()) return 0;
    const IR::Ref N = IR.GetNode(W);
    const auto* H = IR.GetOp<IR::IROp_Header>(N);
    if (H->Op == IR::OP_CONSTANT) Value = IR.GetOp<IR::IROp_Constant>(N)->Constant;
    if (H->Op == IR::OP_INLINECONSTANT) Value = IR.GetOp<IR::IROp_InlineConstant>(N)->Constant;
    return (uint64_t{2} << 56) | static_cast<uint64_t>(H->Op);
  };
  auto Describe = [&](IR::Ref N, const IR::IROp_Header* H, uint64_t* Out) -> bool {
    if (H->Size != IR::OpSize::i8Bit && H->Size != IR::OpSize::i16Bit &&
        H->Size != IR::OpSize::i32Bit && H->Size != IR::OpSize::i64Bit) return false;
    auto Fill = [&](const auto* L) -> bool {
      if (L->Class != IR::RegClass::GPR) return false;
      Out[0] = static_cast<uint64_t>(H->Op);
      Out[1] = static_cast<uint64_t>(H->Size);
      Out[2] = static_cast<uint64_t>(L->Class);
      Out[3] = static_cast<uint64_t>(L->OffsetType);
      Out[4] = L->OffsetScale;
      Out[5] = Operand(L->Addr, Out[6]);
      Out[7] = Operand(L->Offset, Out[8]);
      return true;
    };
    switch (H->Op) {
    case IR::OP_LOADMEM: return Fill(IR.GetOp<IR::IROp_LoadMem>(N));
    case IR::OP_LOADMEMTSO: return Fill(IR.GetOp<IR::IROp_LoadMemTSO>(N));
    case IR::OP_WASMLOADMEM: return Fill(IR.GetOp<IR::IROp_WasmLoadMem>(N));
    case IR::OP_WASMLOADMEMTSO: return Fill(IR.GetOp<IR::IROp_WasmLoadMemTSO>(N));
    default: return false;
    }
  };
  auto It = IR.at(First);
  if (It == IR.end()) return {};
  const auto [N0, H0] = *It;
  if (!Describe(N0, H0, Words.data() + 14)) return {};
  ++It;
  for (unsigned Steps = 0; Steps < 96 && It != IR.end(); ++Steps, ++It) {
    const auto [N, H] = *It;
    if (H->Op == IR::OP_BEGINBLOCK || H->Op == IR::OP_ENDBLOCK ||
        H->Op == IR::OP_EXITFUNCTION || H->Op == IR::OP_JUMP || H->Op == IR::OP_CONDJUMP) break;
    if (!Describe(N, H, Words.data() + 28)) continue;
    if (H3TraceCount == H3TraceCapacity) { ++H3TraceDropped; return {}; }
    Words[12] = Context.CurrentGuestRIP;
    auto& Record = H3TraceRecords[H3TraceCount++];
    Record = Words;
    return {Record.data(), First, N};
  }
  return {};
}
void H3SpanTraceSkipped(LoweringContext& Context, IR::Ref First, uint64_t Gates) {
  const auto Trace = H3SpanTraceBegin(Context, First);
  if (!Trace.Words) return;
  Trace.Words[0] = 7; // rejected before planning
  Trace.Words[1] = Trace.Words[14];
  Trace.Words[4] = 4;
  Trace.Words[13] = Gates;
}
#endif

uint32_t ScalarSize(IR::OpSize Size) {
  switch (Size) {
  case IR::OpSize::i8Bit: return 1;
  case IR::OpSize::i16Bit: return 2;
  case IR::OpSize::i32Bit: return 4;
  case IR::OpSize::i64Bit: return 8;
  default: Require(false, "Wasm64 only supports scalar IR sizes i8/i16/i32/i64"); return 0;
  }
}

uint32_t ContextAccessBytes(IR::OpSize Size) {
  if (Size == IR::OpSize::i128Bit) {
    return 16;
  }
  if (Size == IR::OpSize::i256Bit) {
    return 32;
  }
  return ScalarSize(Size);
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
    Function.I32WrapI64();
    Function.I64ExtendI32S();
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
  if (CacheExtGPR) {
    if (const auto ExtIdx = TryGetExtGPRIndex(Load->Offset, IROp->Size)) {
      const IR::PhysicalRegister Destination(CodeNode);
      Require(!Destination.IsInvalid(), "Wasm64 LoadContext has an invalid destination register");
      Function.LocalGet(WasmExtGPRLocalBase + *ExtIdx);
      Function.LocalSet(LocalForRegister(Destination));
      return;
    }
  }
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
  if (CacheExtGPR) {
    if (const auto ExtIdx = TryGetExtGPRIndex(Store->Offset, IROp->Size)) {
      if (CurrentStoreValueDeadAfterOp && !Store->Value.IsInvalid()) {
        bool IsInline = false;
        if (!Store->Value.IsImmediate()) {
          const auto* VH = IR.GetOp<IR::IROp_Header>(Store->Value);
          IsInline = VH->Op == IR::IROps::OP_INLINECONSTANT || VH->Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET;
        }
        if (!IsInline) {
          const IR::PhysicalRegister SrcReg =
            Store->Value.IsImmediate() ? IR::PhysicalRegister(Store->Value) : IR::PhysicalRegister(IR.GetNode(Store->Value));
          if (SrcReg.AsRegClass() == IR::RegClass::GPR &&
              Function.TryRetargetLastLocalSet(LocalForRegister(SrcReg), WasmExtGPRLocalBase + *ExtIdx)) {
            return;
          }
        }
      }
      EmitValue(Function, IR, Store->Value, GuestEntry);
      Function.LocalSet(WasmExtGPRLocalBase + *ExtIdx);
      return;
    }
  }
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
    if (TryResolveConstantValue(Store->Value, ConstRIP)) {
      LastConstantRIP = ConstRIP;
    } else {
      LastConstantRIP.reset();
    }
  } else if (Store->Offset < RipOffset + sizeof(uint64_t) && Store->Offset + ScalarSize(IROp->Size) > RipOffset) {
    LastConstantRIP.reset();
  }
  constexpr uint32_t Arm64SyscallNrOffset = offsetof(FEXCore::Core::CPUState, GuestExt.SyscallNr);
  if (Store->Offset == Arm64SyscallNrOffset && IROp->Size == IR::OpSize::i64Bit) {
    uint64_t ConstNr = 0;
    if (TryResolveConstantValue(Store->Value, ConstNr)) {
      LastConstantArm64SyscallNr = ConstNr;
    } else {
      LastConstantArm64SyscallNr.reset();
    }
  } else if (Store->Offset < Arm64SyscallNrOffset + sizeof(uint64_t) &&
             Store->Offset + ScalarSize(IROp->Size) > Arm64SyscallNrOffset) {
    LastConstantArm64SyscallNr.reset();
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
  if ((Header->Op != IR::OP_INLINECONSTANT && Header->Op != IR::OP_CONSTANT) || Header->Size != IR::OpSize::i64Bit) {
    return std::nullopt;
  }
  const int64_t Offset = Header->Op == IR::OP_INLINECONSTANT
                           ? std::bit_cast<int64_t>(IR.GetOp<IR::IROp_InlineConstant>(Value)->Constant)
                           : std::bit_cast<int64_t>(IR.GetOp<IR::IROp_Constant>(Value)->Constant);
  constexpr int64_t Page = WasmMemoryPageSize;
  if (Offset < -Page || Offset > Page) {
    return std::nullopt;
  }
  return static_cast<int32_t>(Offset);
}

std::optional<Planned64BitSpan> Plan64BitSpan(LoweringContext& Context, IR::Ref First) {
  const auto& IR = Context.IR;
  auto& Span = Context.Span;
#if defined(WAFEX_H3_NEARBY_PAIR) && defined(WAFEX_SNAPSHOT_COMPILER)
  const auto H3Trace = H3SpanTraceBegin(Context, First);
#endif

  constexpr size_t FixedSlots = 16;
  constexpr size_t ExtSlotStart = FixedSlots + WasmGPRLocalCount;
  constexpr size_t TotalSlots = ExtSlotStart + GuestExtGPRCount;
  static_assert(TotalSlots <= 64);

  auto SlotForReg = [&](IR::PhysicalRegister Reg) -> int {
    if (Reg.AsRegClass() == IR::RegClass::GPRFixed && Reg.Reg < FixedSlots) {
      return static_cast<int>(Reg.Reg);
    }
    if (Reg.AsRegClass() == IR::RegClass::GPR && Reg.Reg < WasmGPRLocalCount) {
      return static_cast<int>(FixedSlots + Reg.Reg);
    }
    return -1;
  };
  auto BaseLocalForSlot = [&](size_t Slot) -> uint32_t {
    if (Slot < FixedSlots) {
      return WasmFixedRegisterLocalBase + static_cast<uint32_t>(Slot);
    }
    if (Slot < ExtSlotStart) {
      return WasmGPRLocalBase + static_cast<uint32_t>(Slot - FixedSlots);
    }
    return WasmExtGPRLocalBase + static_cast<uint32_t>(Slot - ExtSlotStart);
  };

  struct AddrExpr {
    uint32_t BaseLocal {UINT32_MAX};
    uint32_t IndexLocal {UINT32_MAX};
    uint8_t Shift {0};
    int32_t Offset {0};

    bool Valid() const {
      return BaseLocal != UINT32_MAX;
    }
    void Canonicalize() {
      if (IndexLocal != UINT32_MAX && Shift == 0 && BaseLocal > IndexLocal) {
        std::swap(BaseLocal, IndexLocal);
      }
    }
    bool SameStream(const AddrExpr& Other) const {
      return BaseLocal == Other.BaseLocal && IndexLocal == Other.IndexLocal && Shift == Other.Shift;
    }
  };

  std::array<AddrExpr, TotalSlots> Exprs {};
  for (size_t S = 0; S < TotalSlots; ++S) {
    Exprs[S].BaseLocal = BaseLocalForSlot(S);
  }

  auto DeriveFromOp = [&](const std::array<AddrExpr, TotalSlots>& State, IR::Ref Node, const IR::IROp_Header* Op)
    -> std::optional<AddrExpr> {
    if (Op->Size != IR::OpSize::i64Bit) {
      return std::nullopt;
    }
    if (Op->Op == IR::OP_ADD) {
      const auto* Add = IR.GetOp<IR::IROp_Add>(Node);
      auto TryRegPlusDisp = [&](IR::OrderedNodeWrapper RegW, IR::OrderedNodeWrapper DispW) -> std::optional<AddrExpr> {
        if (!RegW.IsImmediate()) {
          return std::nullopt;
        }
        const int S = SlotForReg(IR::PhysicalRegister {RegW});
        if (S < 0 || !State[S].Valid()) {
          return std::nullopt;
        }
        if (const auto D = ReadSpanDisplacement(IR, DispW)) {
          AddrExpr R = State[S];
          const int64_t Sum = static_cast<int64_t>(R.Offset) + *D;
          if (Sum < -16384 || Sum > 16384) {
            return std::nullopt;
          }
          R.Offset = static_cast<int32_t>(Sum);
          return R;
        }
        return std::nullopt;
      };
      if (auto R = TryRegPlusDisp(Add->Src1, Add->Src2)) {
        return R;
      }
      if (auto R = TryRegPlusDisp(Add->Src2, Add->Src1)) {
        return R;
      }
      if (Add->Src1.IsImmediate() && Add->Src2.IsImmediate()) {
        const int S1 = SlotForReg(IR::PhysicalRegister {Add->Src1});
        const int S2 = SlotForReg(IR::PhysicalRegister {Add->Src2});
        if (S1 >= 0 && S2 >= 0 && State[S1].Valid() && State[S2].Valid() &&
            State[S1].IndexLocal == UINT32_MAX && State[S2].IndexLocal == UINT32_MAX) {
          const int64_t Sum = static_cast<int64_t>(State[S1].Offset) + State[S2].Offset;
          if (Sum >= -16384 && Sum <= 16384) {
            AddrExpr R {State[S1].BaseLocal, State[S2].BaseLocal, 0, static_cast<int32_t>(Sum)};
            R.Canonicalize();
            return R;
          }
        }
      }
      return std::nullopt;
    }
    if (Op->Op == IR::OP_SUB) {
      const auto* Sub = IR.GetOp<IR::IROp_Sub>(Node);
      if (Sub->Src1.IsImmediate()) {
        const int S = SlotForReg(IR::PhysicalRegister {Sub->Src1});
        if (S >= 0 && State[S].Valid()) {
          if (const auto D = ReadSpanDisplacement(IR, Sub->Src2)) {
            AddrExpr R = State[S];
            const int64_t Diff = static_cast<int64_t>(R.Offset) - *D;
            if (Diff >= -16384 && Diff <= 16384) {
              R.Offset = static_cast<int32_t>(Diff);
              return R;
            }
          }
        }
      }
      return std::nullopt;
    }
    if (Op->Op == IR::OP_ADDSHIFT) {
      const auto* Add = IR.GetOp<IR::IROp_AddShift>(Node);
      if (Add->Shift != IR::ShiftType::LSL || Add->ShiftAmount > 3 ||
          !Add->Src1.IsImmediate() || !Add->Src2.IsImmediate()) {
        return std::nullopt;
      }
      const int S1 = SlotForReg(IR::PhysicalRegister {Add->Src1});
      const int S2 = SlotForReg(IR::PhysicalRegister {Add->Src2});
      if (S1 >= 0 && S2 >= 0 && State[S1].Valid() && State[S2].Valid() &&
          State[S1].IndexLocal == UINT32_MAX && State[S2].IndexLocal == UINT32_MAX && State[S2].Offset == 0) {
        AddrExpr R {State[S1].BaseLocal, State[S2].BaseLocal, Add->ShiftAmount, State[S1].Offset};
        R.Canonicalize();
        return R;
      }
      return std::nullopt;
    }
    if (Op->Op == IR::OP_WASMADDRSCALEADD) {
      const auto* Scale = IR.GetOp<IR::IROp_WasmAddrScaleAdd>(Node);
      if (Scale->Shift > 3 || !Scale->Base.IsImmediate() || !Scale->Index.IsImmediate()) {
        return std::nullopt;
      }
      const int S1 = SlotForReg(IR::PhysicalRegister {Scale->Base});
      const int S2 = SlotForReg(IR::PhysicalRegister {Scale->Index});
      if (S1 >= 0 && S2 >= 0 && State[S1].Valid() && State[S2].Valid() &&
          State[S1].IndexLocal == UINT32_MAX && State[S2].IndexLocal == UINT32_MAX && State[S2].Offset == 0) {
        const int64_t Sum = static_cast<int64_t>(State[S1].Offset) + Scale->Disp;
        if (Sum >= -16384 && Sum <= 16384) {
          AddrExpr R {State[S1].BaseLocal, State[S2].BaseLocal, Scale->Shift, static_cast<int32_t>(Sum)};
          R.Canonicalize();
          return R;
        }
      }
      return std::nullopt;
    }
    if (Op->Op == IR::OP_STOREREGISTER) {
      const auto* Move = IR.GetOp<IR::IROp_StoreRegister>(Node);
      if (Move->Value.IsImmediate()) {
        const int S = SlotForReg(IR::PhysicalRegister {Move->Value});
        if (S >= 0 && State[S].Valid()) {
          return State[S];
        }
      }
      return std::nullopt;
    }
    if (Op->Op == IR::OP_COPY) {
      const auto* Copy = IR.GetOp<IR::IROp_Copy>(Node);
      if (Copy->Source.IsImmediate()) {
        const int S = SlotForReg(IR::PhysicalRegister {Copy->Source});
        if (S >= 0 && State[S].Valid()) {
          return State[S];
        }
      }
      return std::nullopt;
    }
    if (Op->Op == IR::OP_LOADREGISTER) {
      const auto* Load = IR.GetOp<IR::IROp_LoadRegister>(Node);
      if (Load->Class == IR::RegClass::GPR && Load->Reg < FixedSlots && State[Load->Reg].Valid()) {
        return State[Load->Reg];
      }
      return std::nullopt;
    }
    if (Op->Op == IR::OP_LOADCONTEXT && Context.CacheExtGPR) {
      const auto* Load = IR.GetOp<IR::IROp_LoadContext>(Node);
      if (Load->Class == IR::RegClass::GPR) {
        if (const auto ExtIdx = TryGetExtGPRIndex(Load->Offset, Op->Size)) {
          const size_t ExtSlot = ExtSlotStart + *ExtIdx;
          if (State[ExtSlot].Valid()) {
            return State[ExtSlot];
          }
        }
      }
      return std::nullopt;
    }
    return std::nullopt;
  };

  // Look back up to 4 instructions before First in the same block to recover
  // affine base/index expressions whose source registers are still live.
  struct LookbackItem {
    IR::Ref Node;
    const IR::IROp_Header* Op;
  };
  std::array<LookbackItem, 8> Lookback {};
  size_t LookbackCount = 0;
  struct PriorAlignItem {
    IR::OrderedNodeWrapper Addr {};
    AddrExpr Expr {};
    uint32_t Align {0};
  };
  std::array<PriorAlignItem, 4> PriorAligns {};
  uint32_t PriorAlignCount = 0;
  auto Prev = IR.at(First);
  while (Prev != IR.begin() && LookbackCount < Lookback.size()) {
    --Prev;
    const auto [PNode, POp] = *Prev;
    if (POp->Op == IR::OP_BEGINBLOCK) {
      break;
    }
    // A materialized constant can reuse a register that previously held a
    // base address. Replay that write to invalidate the stale expression.
    if (POp->Op == IR::OP_GUESTOPCODE || POp->Op == IR::OP_INLINECONSTANT || POp->Op == IR::OP_INVALIDATEFLAGS) {
      continue;
    }
    if (POp->Op == IR::OP_WASMCHECKALIGNMENT && LookbackCount == 0 && PriorAlignCount < PriorAligns.size()) {
      const auto* AlignOp = IR.GetOp<IR::IROp_WasmCheckAlignment>(PNode);
      if (AlignOp->Alignment > 1 && std::has_single_bit(AlignOp->Alignment) &&
          AlignOp->Alignment <= 64 && !AlignOp->Addr.IsInvalid()) {
        PriorAligns[PriorAlignCount++] = {AlignOp->Addr, {}, AlignOp->Alignment};
        continue;
      }
    }
    if (POp->Size == IR::OpSize::i64Bit &&
        (POp->Op == IR::OP_CONSTANT || POp->Op == IR::OP_ADD || POp->Op == IR::OP_SUB || POp->Op == IR::OP_ADDSHIFT ||
         POp->Op == IR::OP_WASMADDRSCALEADD ||
         POp->Op == IR::OP_STOREREGISTER || POp->Op == IR::OP_COPY ||
         (POp->Op == IR::OP_LOADREGISTER && IR.GetOp<IR::IROp_LoadRegister>(PNode)->Class == IR::RegClass::GPR) ||
         (Context.CacheExtGPR && POp->Op == IR::OP_LOADCONTEXT &&
          IR.GetOp<IR::IROp_LoadContext>(PNode)->Class == IR::RegClass::GPR &&
          TryGetExtGPRIndex(IR.GetOp<IR::IROp_LoadContext>(PNode)->Offset, POp->Size).has_value()))) {
      Lookback[LookbackCount++] = {PNode, POp};
      continue;
    }
    break;
  }
  if (LookbackCount > 0) {
    auto TempExprs = Exprs;
    uint64_t WrittenMask = 0;
    for (size_t I = LookbackCount; I-- > 0;) {
      const int DestSlot = SlotForReg(IR::PhysicalRegister {Lookback[I].Node});
      if (DestSlot < 0) {
        continue;
      }
      WrittenMask |= (uint64_t {1} << DestSlot);
      if (auto Derived = DeriveFromOp(TempExprs, Lookback[I].Node, Lookback[I].Op)) {
        TempExprs[DestSlot] = *Derived;
      } else {
        TempExprs[DestSlot] = {};
      }
    }
    auto SlotForBaseLocal = [&](uint32_t Local) noexcept -> int {
      if (Local == UINT32_MAX) {
        return -1;
      }
      for (size_t S = 0; S < ExtSlotStart; ++S) {
        if (BaseLocalForSlot(S) == Local) {
          return static_cast<int>(S);
        }
      }
      return -1;
    };
    for (size_t S = 0; S < ExtSlotStart; ++S) {
      if ((WrittenMask & (uint64_t {1} << S)) == 0) {
        continue;
      }
      const auto& E = TempExprs[S];
      if (!E.Valid()) {
        Exprs[S] = {};
        continue;
      }
      const int B = SlotForBaseLocal(E.BaseLocal);
      const int Idx = SlotForBaseLocal(E.IndexLocal);
      if ((B >= 0 && (WrittenMask & (uint64_t {1} << B)) != 0) ||
          (Idx >= 0 && (WrittenMask & (uint64_t {1} << Idx)) != 0)) {
        Exprs[S] = {};
      } else {
        Exprs[S] = E;
      }
    }
  }

  auto ResolveMemExpr = [&](IR::OrderedNodeWrapper AddrW, IR::OrderedNodeWrapper OffsetW,
                            IR::MemOffsetType OffsetType, uint8_t OffsetScale) -> std::optional<AddrExpr> {
    if (!AddrW.IsImmediate()) {
      return std::nullopt;
    }
    const int BaseSlot = SlotForReg(IR::PhysicalRegister {AddrW});
    if (BaseSlot < 0 || !Exprs[BaseSlot].Valid()) {
      return std::nullopt;
    }
    AddrExpr BaseExpr = Exprs[BaseSlot];
    if (OffsetW.IsInvalid()) {
      return BaseExpr;
    }
    if (OffsetType != IR::MemOffsetType::SXTX) {
      return std::nullopt;
    }
    if (OffsetScale == 1) {
      if (const auto D = ReadSpanDisplacement(IR, OffsetW)) {
        const int64_t Sum = static_cast<int64_t>(BaseExpr.Offset) + *D;
        if (Sum < -16384 || Sum > 16384) {
          return std::nullopt;
        }
        BaseExpr.Offset = static_cast<int32_t>(Sum);
        return BaseExpr;
      }
    }
    if (OffsetW.IsImmediate() && std::has_single_bit(OffsetScale) && OffsetScale <= 16) {
      const int IdxSlot = SlotForReg(IR::PhysicalRegister {OffsetW});
      if (IdxSlot >= 0 && Exprs[IdxSlot].Valid() &&
          BaseExpr.IndexLocal == UINT32_MAX && Exprs[IdxSlot].IndexLocal == UINT32_MAX) {
        // H2-w377: Fold constant displacement on scaled index:
        //   (Base + BaseOff) + ((Idx + IdxOff) << Shift)
        //   == Base + (Idx << Shift) + (BaseOff + (IdxOff << Shift)).
        const uint8_t Shift = static_cast<uint8_t>(std::countr_zero(OffsetScale));
        const int64_t ScaledIdxOff = static_cast<int64_t>(Exprs[IdxSlot].Offset) << Shift;
        const int64_t Sum = static_cast<int64_t>(BaseExpr.Offset) + ScaledIdxOff;
        if (Sum >= -16384 && Sum <= 16384) {
          BaseExpr.IndexLocal = Exprs[IdxSlot].BaseLocal;
          BaseExpr.Shift = Shift;
          BaseExpr.Offset = static_cast<int32_t>(Sum);
          BaseExpr.Canonicalize();
          return BaseExpr;
        }
      }
    }
    return std::nullopt;
  };

  // Resolve PriorAligns against the pre-span Exprs snapshot before the scan
  // loop below reuses scratch temp registers (e.g. movaps 0x20/0x30(%rsi)).
  for (uint32_t I = 0; I < PriorAlignCount; ++I) {
    if (const auto Expr = ResolveMemExpr(PriorAligns[I].Addr, IR::OrderedNodeWrapper {}, IR::MemOffsetType::SXTX, 1)) {
      PriorAligns[I].Expr = *Expr;
    }
  }

  struct SpanStream : Planned64BitSpanStream {
    bool TryAdd(const AddrExpr& Expr, uint32_t Width, bool IsWrite) {
      if (Count == 0) {
        BaseLocal = Expr.BaseLocal;
        IndexLocal = Expr.IndexLocal;
        Shift = Expr.Shift;
        Low = Expr.Offset;
        High = Expr.Offset + static_cast<int32_t>(Width);
        Count = 1;
        HasRead = !IsWrite;
        HasWrite = IsWrite;
        return true;
      }
      if (BaseLocal != Expr.BaseLocal || IndexLocal != Expr.IndexLocal || Shift != Expr.Shift) {
        return false;
      }
      const int32_t NewLow = std::min(Low, Expr.Offset);
      const int32_t NewHigh = std::max(High, Expr.Offset + static_cast<int32_t>(Width));
      if (static_cast<uint32_t>(NewHigh - NewLow) > WasmMemoryPageSize) {
        return false;
      }
      Low = NewLow;
      High = NewHigh;
      ++Count;
      HasRead = HasRead || !IsWrite;
      HasWrite = HasWrite || IsWrite;
      return true;
    }
  };

  SpanStream Stream0, Stream1;
  struct PendingAlignItem {
    AddrExpr Expr {};
    uint32_t Align {0};
    IR::Ref Node {nullptr};
    uint32_t SeenMemCount {0};
  };
  std::array<PendingAlignItem, 16> PendingAligns {};
  uint32_t PendingAlignCount = 0;
  uint32_t Count = 0;
#if defined(WAFEX_H3_NEARBY_PAIR) && defined(WAFEX_SNAPSHOT_COMPILER)
  auto H3Stop = [&](uint64_t Reason) { if (H3Trace.Words) H3Trace.Words[0] = Reason; };
  auto H3Finish = [&](uint64_t Outcome) {
    if (!H3Trace.Words) return;
    auto* W = H3Trace.Words;
    W[3] = Count;
    W[4] = Outcome;
    W[5] = Stream0.BaseLocal;
    W[6] = Stream0.IndexLocal;
    W[7] = Stream0.Shift;
    W[8] = static_cast<uint64_t>(static_cast<int64_t>(Stream0.Low));
    W[9] = static_cast<uint64_t>(static_cast<int64_t>(Stream0.High));
    W[10] = Stream0.Count;
    W[11] = Stream1.Count;
  };
#endif
  uint32_t WriteMask = 0;
  uint32_t StreamMask = 0;
  uint32_t VectorMask = 0;
  IR::Ref LastMemNode = nullptr;
  uint32_t SavedBeforeStream1Count = 0;
  IR::Ref SavedBeforeStream1LastNode = nullptr;

  auto AddMemOp = [&](const AddrExpr& Expr, uint32_t Width, bool IsWrite, bool IsVector) -> bool {
    uint32_t StreamIdx = 0;
    if (!Stream0.TryAdd(Expr, Width, IsWrite)) {
      if (Stream0.Count > 0 && Stream0.BaseLocal == Expr.BaseLocal && Stream0.IndexLocal == Expr.IndexLocal &&
          Stream0.Shift == Expr.Shift) {
        return false;
      }
      if (Stream1.Count == 0) {
        SavedBeforeStream1Count = Count;
        SavedBeforeStream1LastNode = LastMemNode;
      }
      if (!Stream1.TryAdd(Expr, Width, IsWrite)) {
        return false;
      }
      StreamIdx = 1;
    }
    Span.Offsets[Count] = Expr.Offset;
    if (IsWrite) {
      WriteMask |= (1U << Count);
    }
    if (StreamIdx != 0) {
      StreamMask |= (1U << Count);
    }
    if (IsVector) {
      VectorMask |= (1U << Count);
    }
    ++Count;
    return true;
  };

#if defined(WAFEX_H3_AFFINE_READ) && defined(WAFEX_SNAPSHOT_COMPILER)
  bool AffineSecondUsed = false;
  // Recover only a second scalar read from a stable fixed GPR. Replay a
  // bounded pure-register suffix into symbolic values at span entry. No
  // loaded value is a base, and no guest-register or memory write is crossed.
  auto ResolveAffineSecond = [&](IR::Ref At, IR::OrderedNodeWrapper Addr,
                                 IR::OrderedNodeWrapper Offset, IR::MemOffsetType Type,
                                 uint8_t Scale) -> std::optional<AddrExpr> {
    if (Count != 1 || Stream0.Count != 1 || Stream1.Count != 0 || !Stream0.HasRead ||
        Stream0.HasWrite || WriteMask || VectorMask || Stream0.IndexLocal != UINT32_MAX ||
        Stream0.Shift != 0 || Stream0.BaseLocal < WasmFixedRegisterLocalBase ||
        Stream0.BaseLocal - WasmFixedRegisterLocalBase >= FixedSlots || !Addr.IsImmediate())
      return std::nullopt;

    const int Root = static_cast<int>(Stream0.BaseLocal - WasmFixedRegisterLocalBase);
    if (SlotForReg(IR::PhysicalRegister {First}) == Root) return std::nullopt;
    ++H3AffineAttempts; // eligible bounded replay, not an accepted span

    enum class Kind : uint8_t { Unknown, Base, Constant };
    struct Value { Kind K {Kind::Unknown}; int32_t Disp {0}; };
    std::array<Value, TotalSlots> Values {};
    Values[Root] = {Kind::Base, 0};
    auto Read = [&](IR::OrderedNodeWrapper W) -> Value {
      if (const auto D = ReadSpanDisplacement(IR, W)) return {Kind::Constant, *D};
      if (W.IsInvalid()) return {};
      int Slot = -1;
      if (W.IsImmediate()) Slot = SlotForReg(IR::PhysicalRegister {W});
      else {
        const auto* H = IR.GetOp<IR::IROp_Header>(W);
        if (!IR::GetHasDest(H->Op) || H->Op == IR::OP_INLINECONSTANT ||
            H->Op == IR::OP_INLINEENTRYPOINTOFFSET) return {};
        Slot = SlotForReg(IR::PhysicalRegister {IR.GetNode(W)});
      }
      return Slot >= 0 ? Values[Slot] : Value {};
    };
    auto PureTemp = [&](IR::Ref N, const IR::IROp_Header* H) -> bool {
      if (H->Op == IR::OP_GUESTOPCODE || H->Op == IR::OP_INLINECONSTANT) return true;
      if (H->Size != IR::OpSize::i64Bit ||
          (H->Op != IR::OP_CONSTANT && H->Op != IR::OP_COPY && H->Op != IR::OP_ADD &&
           H->Op != IR::OP_SUB && H->Op != IR::OP_LOADREGISTER)) return false;
      const int Slot = SlotForReg(IR::PhysicalRegister {N});
      return Slot >= static_cast<int>(FixedSlots) && Slot < static_cast<int>(ExtSlotStart);
    };
    // Constants can be materialized just before First. Only include a pure
    // suffix with temporary destinations; the fixed root cannot change there.
    auto Start = IR.at(First);
    for (unsigned N = 0; Start != IR.begin() && N < 8; ++N) {
      auto Prev = Start;
      --Prev;
      const auto [Node, Header] = *Prev;
      if (!PureTemp(Node, Header)) break;
      Start = Prev;
    }
    auto It = Start;
    for (unsigned Steps = 0; It != IR.end() && Steps < 104; ++Steps, ++It) {
      const auto [Node, H] = *It;
      if (Node == At) {
        const Value Base = Read(Addr);
        if (Base.K != Kind::Base) return std::nullopt;
        int64_t Disp = Base.Disp;
        if (!Offset.IsInvalid()) {
          if (Type != IR::MemOffsetType::SXTX || Scale != 1) return std::nullopt;
          const Value Off = Read(Offset);
          if (Off.K != Kind::Constant) return std::nullopt;
          Disp += Off.Disp;
        }
        if (Disp < -16384 || Disp > 16384) return std::nullopt;
        return AddrExpr {Stream0.BaseLocal, UINT32_MAX, 0, static_cast<int32_t>(Disp)};
      }
      if (Node == First) {
        // The first load's result is unknown, even when assigned a GPR.
        const int Dest = SlotForReg(IR::PhysicalRegister {Node});
        if (Dest == Root) return std::nullopt;
        if (Dest >= 0) Values[Dest] = {};
        continue;
      }
      if (!PureTemp(Node, H)) return std::nullopt;
      if (H->Op == IR::OP_GUESTOPCODE || H->Op == IR::OP_INLINECONSTANT) continue;
      const int Dest = SlotForReg(IR::PhysicalRegister {Node});
      Value Result {};
      if (H->Op == IR::OP_CONSTANT) {
        const int64_t C = std::bit_cast<int64_t>(IR.GetOp<IR::IROp_Constant>(Node)->Constant);
        if (C < -static_cast<int64_t>(WasmMemoryPageSize) || C > static_cast<int64_t>(WasmMemoryPageSize))
          return std::nullopt;
        Result = {Kind::Constant, static_cast<int32_t>(C)};
      } else if (H->Op == IR::OP_COPY) {
        Result = Read(IR.GetOp<IR::IROp_Copy>(Node)->Source);
      } else if (H->Op == IR::OP_LOADREGISTER) {
        const auto* Load = IR.GetOp<IR::IROp_LoadRegister>(Node);
        if (Load->Class != IR::RegClass::GPR || Load->Reg >= FixedSlots) return std::nullopt;
        Result = Values[Load->Reg];
      } else if (H->Op == IR::OP_ADD || H->Op == IR::OP_SUB) {
        const bool Sub = H->Op == IR::OP_SUB;
        const auto A = Sub ? IR.GetOp<IR::IROp_Sub>(Node)->Src1 : IR.GetOp<IR::IROp_Add>(Node)->Src1;
        const auto B = Sub ? IR.GetOp<IR::IROp_Sub>(Node)->Src2 : IR.GetOp<IR::IROp_Add>(Node)->Src2;
        Value L = Read(A), R = Read(B);
        if (!Sub && L.K == Kind::Constant && R.K == Kind::Base) std::swap(L, R);
        if ((L.K != Kind::Base && L.K != Kind::Constant) || R.K != Kind::Constant)
          return std::nullopt;
        const int64_t D = static_cast<int64_t>(L.Disp) + (Sub ? -static_cast<int64_t>(R.Disp) : R.Disp);
        if (D < -16384 || D > 16384) return std::nullopt;
        Result = {L.K, static_cast<int32_t>(D)};
      }
      if (Result.K == Kind::Unknown) return std::nullopt;
      Values[Dest] = Result;
    }
    return std::nullopt;
  };
#endif

  auto It = IR.at(First);
  for (unsigned Steps = 0; Steps < 96 && It != IR.end() && Count < Span.Offsets.size(); ++Steps, ++It) {
#if defined(WAFEX_H3_AFFINE_READ) && defined(WAFEX_SNAPSHOT_COMPILER)
    if (AffineSecondUsed && Count >= 2) break;
#endif
    const auto [Node, Op] = *It;
#if defined(WAFEX_H3_NEARBY_PAIR) && defined(WAFEX_SNAPSHOT_COMPILER)
    if (H3Trace.Words) {
      H3Trace.Words[0] = 6; // last visited operation, unless a specific stop follows
      H3Trace.Words[1] = static_cast<uint64_t>(Op->Op);
      H3Trace.Words[2] = Steps + 1;
    }
#endif
    if (Op->Op == IR::OP_GUESTOPCODE || Op->Op == IR::OP_INLINECONSTANT || Op->Op == IR::OP_INVALIDATEFLAGS ||
        Op->Op == IR::OP_STOREPF || Op->Op == IR::OP_STOREAF || Op->Op == IR::OP_STORENZCV ||
        Op->Op == IR::OP_CARRYINVERT || Op->Op == IR::OP_PREFETCH) {
      continue;
    }
    if (Op->Op == IR::OP_WASMCHECKALIGNMENT) {
      const auto* AlignOp = IR.GetOp<IR::IROp_WasmCheckAlignment>(Node);
      if (AlignOp->Alignment == 0 || !std::has_single_bit(AlignOp->Alignment) ||
          AlignOp->Alignment > 64 || AlignOp->Addr.IsInvalid()) {
#if defined(WAFEX_H3_NEARBY_PAIR) && defined(WAFEX_SNAPSHOT_COMPILER)
        H3Stop(1);
#endif
        break;
      }
      if (AlignOp->Alignment == 1) {
        continue;
      }
      const auto Expr = ResolveMemExpr(AlignOp->Addr, IR::OrderedNodeWrapper {}, IR::MemOffsetType::SXTX, 1);
      if (!Expr || PendingAlignCount >= PendingAligns.size()) {
#if defined(WAFEX_H3_NEARBY_PAIR) && defined(WAFEX_SNAPSHOT_COMPILER)
        H3Stop(2);
#endif
        break;
      }
      PendingAligns[PendingAlignCount++] = {*Expr, AlignOp->Alignment, Node, Count};
      continue;
    }

    auto HandleLoad = [&](const auto* Load, bool AllowVector128) -> bool {
#if defined(WAFEX_H3_NEARBY_PAIR) && defined(WAFEX_SNAPSHOT_COMPILER)
      auto TraceLoad = [&](uint64_t State, const AddrExpr* E = nullptr) {
        if (!H3Trace.Words) return;
        const size_t Offset = Node == H3Trace.First ? 14 : Node == H3Trace.Second ? 28 : H3TraceWords;
        if (Offset == H3TraceWords) return;
        auto* W = H3Trace.Words + Offset;
        W[9] = State;
        if (E) {
          W[10] = E->BaseLocal;
          W[11] = E->IndexLocal;
          W[12] = E->Shift;
          W[13] = static_cast<uint64_t>(static_cast<int64_t>(E->Offset));
        }
      };
#endif
      const IR::PhysicalRegister Dest {Node};
      if (Dest.IsInvalid()) {
#if defined(WAFEX_H3_NEARBY_PAIR) && defined(WAFEX_SNAPSHOT_COMPILER)
        TraceLoad(1);
#endif
        return false;
      }
      uint32_t Width = 0;
      bool IsVector = false;
      if (Load->Class == IR::RegClass::GPR) {
        if (Op->Size != IR::OpSize::i8Bit && Op->Size != IR::OpSize::i16Bit &&
            Op->Size != IR::OpSize::i32Bit && Op->Size != IR::OpSize::i64Bit) {
#if defined(WAFEX_H3_NEARBY_PAIR) && defined(WAFEX_SNAPSHOT_COMPILER)
          TraceLoad(2);
#endif
          return false;
        }
        Width = ScalarSize(Op->Size);
      } else if (AllowVector128 && Load->Class == IR::RegClass::FPR && Op->Size == IR::OpSize::i128Bit) {
        Width = 16;
        IsVector = true;
      } else {
#if defined(WAFEX_H3_NEARBY_PAIR) && defined(WAFEX_SNAPSHOT_COMPILER)
        TraceLoad(2);
#endif
        return false;
      }
      auto Expr = ResolveMemExpr(Load->Addr, Load->Offset, Load->OffsetType, Load->OffsetScale);
#if defined(WAFEX_H3_AFFINE_READ) && defined(WAFEX_SNAPSHOT_COMPILER)
      if (!Expr && !IsVector && Node != First)
      {
        Expr = ResolveAffineSecond(Node, Load->Addr, Load->Offset, Load->OffsetType, Load->OffsetScale);
        AffineSecondUsed = Expr.has_value();
      }
#endif
      if (!Expr) {
#if defined(WAFEX_H3_NEARBY_PAIR) && defined(WAFEX_SNAPSHOT_COMPILER)
        TraceLoad(3);
#endif
        return false;
      }
      if (!AddMemOp(*Expr, Width, false, IsVector)) {
#if defined(WAFEX_H3_NEARBY_PAIR) && defined(WAFEX_SNAPSHOT_COMPILER)
        TraceLoad(4, &*Expr);
#endif
        return false;
      }
#if defined(WAFEX_H3_NEARBY_PAIR) && defined(WAFEX_SNAPSHOT_COMPILER)
      TraceLoad(5, &*Expr);
#endif
      if (!IsVector) {
        if (const int DestSlot = SlotForReg(Dest); DestSlot >= 0) {
          Exprs[DestSlot] = {};
        }
      }
      return true;
    };

    auto HandleStore = [&](const auto* Store, bool AllowVector128) -> bool {
      uint32_t Width = 0;
      bool IsVector = false;
      if (Store->Class == IR::RegClass::GPR) {
        if (Op->Size != IR::OpSize::i8Bit && Op->Size != IR::OpSize::i16Bit &&
            Op->Size != IR::OpSize::i32Bit && Op->Size != IR::OpSize::i64Bit) {
          return false;
        }
        Width = ScalarSize(Op->Size);
      } else if (AllowVector128 && Store->Class == IR::RegClass::FPR && Op->Size == IR::OpSize::i128Bit) {
        Width = 16;
        IsVector = true;
      } else {
        return false;
      }
      const auto Expr = ResolveMemExpr(Store->Addr, Store->Offset, Store->OffsetType, Store->OffsetScale);
      return Expr && AddMemOp(*Expr, Width, true, IsVector);
    };

    if (Op->Op == IR::OP_WASMLOADMEM) {
      if (!HandleLoad(IR.GetOp<IR::IROp_WasmLoadMem>(Node), true)) {
#if defined(WAFEX_H3_NEARBY_PAIR) && defined(WAFEX_SNAPSHOT_COMPILER)
        H3Stop(3);
#endif
        break;
      }
      LastMemNode = Node;
      continue;
    }
    if (Op->Op == IR::OP_WASMLOADMEMTSO) {
      if (!HandleLoad(IR.GetOp<IR::IROp_WasmLoadMemTSO>(Node), false)) {
#if defined(WAFEX_H3_NEARBY_PAIR) && defined(WAFEX_SNAPSHOT_COMPILER)
        H3Stop(3);
#endif
        break;
      }
      LastMemNode = Node;
      continue;
    }
    if (Op->Op == IR::OP_LOADMEM) {
      if (!HandleLoad(IR.GetOp<IR::IROp_LoadMem>(Node), true)) {
#if defined(WAFEX_H3_NEARBY_PAIR) && defined(WAFEX_SNAPSHOT_COMPILER)
        H3Stop(3);
#endif
        break;
      }
      LastMemNode = Node;
      continue;
    }
    if (Op->Op == IR::OP_LOADMEMTSO) {
      if (!HandleLoad(IR.GetOp<IR::IROp_LoadMemTSO>(Node), false)) {
#if defined(WAFEX_H3_NEARBY_PAIR) && defined(WAFEX_SNAPSHOT_COMPILER)
        H3Stop(3);
#endif
        break;
      }
      LastMemNode = Node;
      continue;
    }
    if (Op->Op == IR::OP_STOREMEM) {
      if (!HandleStore(IR.GetOp<IR::IROp_StoreMem>(Node), true)) {
#if defined(WAFEX_H3_NEARBY_PAIR) && defined(WAFEX_SNAPSHOT_COMPILER)
        H3Stop(4);
#endif
        break;
      }
      LastMemNode = Node;
      continue;
    }
    if (Op->Op == IR::OP_STOREMEMTSO) {
      if (!HandleStore(IR.GetOp<IR::IROp_StoreMemTSO>(Node), false)) {
#if defined(WAFEX_H3_NEARBY_PAIR) && defined(WAFEX_SNAPSHOT_COMPILER)
        H3Stop(4);
#endif
        break;
      }
      LastMemNode = Node;
      continue;
    }

    if (Op->Op == IR::OP_ADD || Op->Op == IR::OP_SUB || Op->Op == IR::OP_ADDSHIFT ||
        Op->Op == IR::OP_WASMADDRSCALEADD ||
        Op->Op == IR::OP_STOREREGISTER || Op->Op == IR::OP_COPY || Op->Op == IR::OP_LOADREGISTER ||
        Op->Op == IR::OP_LOADCONTEXT) {
      if (Op->Op == IR::OP_LOADCONTEXT &&
          !(Context.CacheExtGPR && IR.GetOp<IR::IROp_LoadContext>(Node)->Class == IR::RegClass::GPR &&
            TryGetExtGPRIndex(IR.GetOp<IR::IROp_LoadContext>(Node)->Offset, Op->Size).has_value())) {
#if defined(WAFEX_H3_NEARBY_PAIR) && defined(WAFEX_SNAPSHOT_COMPILER)
        H3Stop(5);
#endif
        break;
      }
      const int DestSlot = SlotForReg(IR::PhysicalRegister {Node});
      if (DestSlot >= 0) {
        if (auto Derived = DeriveFromOp(Exprs, Node, Op)) {
          Exprs[DestSlot] = *Derived;
        } else {
          Exprs[DestSlot] = {};
        }
      }
      continue;
    }
    if (Op->Op == IR::OP_STORECONTEXT && Context.CacheExtGPR) {
      const auto* Store = IR.GetOp<IR::IROp_StoreContext>(Node);
      if (Store->Class == IR::RegClass::GPR) {
        if (const auto ExtIdx = TryGetExtGPRIndex(Store->Offset, Op->Size)) {
          Exprs[ExtSlotStart + *ExtIdx] = {};
          continue;
        }
      }
    }

    switch (Op->Op) {
    case IR::OP_ADDWITHFLAGS:
    case IR::OP_SUBWITHFLAGS:
    case IR::OP_ADDNZCV:
    case IR::OP_SUBNZCV:
    case IR::OP_ADDSHIFT:
    case IR::OP_SUBSHIFT:
    case IR::OP_AND:
    case IR::OP_OR:
    case IR::OP_XOR:
    case IR::OP_ANDN:
    case IR::OP_ANDSHIFT:
    case IR::OP_XORSHIFT:
    case IR::OP_XORNSHIFT:
    case IR::OP_WASMMADD:
    case IR::OP_WASMMASKALU:
    case IR::OP_WASMSHIFTALU:
    case IR::OP_WASMBITSELECT:
    case IR::OP_WASMEXTENDALU:
    case IR::OP_WASMMINMAX:
    case IR::OP_WASMABS:
    case IR::OP_ORLSHL:
    case IR::OP_ORLSHR:
    case IR::OP_ORNROR:
    case IR::OP_ANDWITHFLAGS:
    case IR::OP_NOT:
    case IR::OP_NEG:
    case IR::OP_PARITY:
    case IR::OP_LSHL:
    case IR::OP_LSHR:
    case IR::OP_ASHR:
    case IR::OP_ROR:
    case IR::OP_EXTR:
    case IR::OP_BFE:
    case IR::OP_SBFE:
    case IR::OP_BFI:
    case IR::OP_BFXIL:
    case IR::OP_MUL:
    case IR::OP_UMUL:
    case IR::OP_UMULL:
    case IR::OP_SMULL:
    case IR::OP_MULH:
    case IR::OP_UMULH:
    case IR::OP_CONSTANT:
    case IR::OP_VMOV:
    case IR::OP_VECTORIMM:
    case IR::OP_VADD:
    case IR::OP_VSUB:
    case IR::OP_VMUL:
    case IR::OP_VAND:
    case IR::OP_VOR:
    case IR::OP_VXOR:
    case IR::OP_VNOT:
    case IR::OP_VBSL:
    case IR::OP_VFADD:
    case IR::OP_VFSUB:
    case IR::OP_VFMUL:
    case IR::OP_VFDIV:
    case IR::OP_VFABS:
    case IR::OP_VFNEG:
    case IR::OP_VZIP:
    case IR::OP_VZIP2:
    case IR::OP_VUNZIP:
    case IR::OP_VUNZIP2:
    case IR::OP_VTRN:
    case IR::OP_VTRN2:
    case IR::OP_VREV32:
    case IR::OP_VREV64:
    case IR::OP_VTBL1:
    case IR::OP_VTBL2:
    case IR::OP_VTBX1:
    case IR::OP_VSMULL:
    case IR::OP_VUMULL:
    case IR::OP_VSMULL2:
    case IR::OP_VUMULL2:
    case IR::OP_VECTOR_STOF:
    case IR::OP_VUSHL:
    case IR::OP_VUSHR:
    case IR::OP_VSSHR:
    case IR::OP_VUMIN:
    case IR::OP_VUMAX:
    case IR::OP_VSMIN:
    case IR::OP_VSMAX:
    case IR::OP_VEXTR:
    case IR::OP_SELECT: {
      if (const int DestSlot = SlotForReg(IR::PhysicalRegister {Node}); DestSlot >= 0) {
        Exprs[DestSlot] = {};
      }
      continue;
    }
    case IR::OP_VFMLA:
    case IR::OP_VFMLS:
    case IR::OP_VFNMLA:
    case IR::OP_VFNMLS:
    case IR::OP_VFMLASCALARINSERT:
    case IR::OP_VFMLSSCALARINSERT:
    case IR::OP_VFNMLASCALARINSERT:
    case IR::OP_VFNMLSSCALARINSERT:
    case IR::OP_VFRECP:
    case IR::OP_VFRSQRT:
    case IR::OP_VFRECPSCALARINSERT:
    case IR::OP_VFRSQRTSCALARINSERT:
    case IR::OP_VFCMPEQ:
    case IR::OP_VFCMPNEQ:
    case IR::OP_VFCMPLT:
    case IR::OP_VFCMPGT:
    case IR::OP_VFCMPLE:
    case IR::OP_VFCMPORD:
    case IR::OP_VFCMPUNO:
    case IR::OP_VFMIN:
    case IR::OP_VFMAX: {
      if (Context.SystemImports != nullptr && Context.SystemImports->NativeFloatMath) {
        continue;
      }
      break;
    }
    default:
      break;
    }
#if defined(WAFEX_H3_NEARBY_PAIR) && defined(WAFEX_SNAPSHOT_COMPILER)
    H3Stop(6);
#endif
    break;
  }

  if (Stream1.Count == 1 && !Stream0.HasWrite && Stream0.Count >= 2 &&
      Count == SavedBeforeStream1Count + 1 && SavedBeforeStream1LastNode != nullptr) {
    // Phase 2A (H1 W260) + H1 W277b: Keep a profitable Stream0 read span
    // (including 2-load narrow pairs like match[0..1] / scan[0..1]) when a
    // trailing singleton Stream1 read follows it.
    Stream1 = {};
    Count = SavedBeforeStream1Count;
    LastMemNode = SavedBeforeStream1LastNode;
    StreamMask &= ((1U << Count) - 1U);
    WriteMask &= ((1U << Count) - 1U);
    VectorMask &= ((1U << Count) - 1U);
    while (PendingAlignCount > 0 && PendingAligns[PendingAlignCount - 1].SeenMemCount >= Count) {
      --PendingAlignCount;
    }
  }
  if (Stream1.Count == 0 ? (Stream0.Count < 2u)
                         : (Stream0.Count < 2 || (Stream1.Count < 2 && !(Stream0.HasWrite && Stream1.Count == 1)))) {
#if defined(WAFEX_H3_NEARBY_PAIR) && defined(WAFEX_SNAPSHOT_COMPILER)
    H3Finish(1); // insufficient compatible streams
#endif
    return std::nullopt;
  }

  Span.ElidedAlignCount = 0;
  for (uint32_t I = 0; I < PendingAlignCount; ++I) {
    const auto& PA = PendingAligns[I];
    if (PA.SeenMemCount >= Count) {
      continue;
    }
    Planned64BitSpanStream* TargetStream = nullptr;
    if (Stream0.Count > 0 && Stream0.BaseLocal == PA.Expr.BaseLocal &&
        Stream0.IndexLocal == PA.Expr.IndexLocal && Stream0.Shift == PA.Expr.Shift) {
      TargetStream = &Stream0;
    } else if (Stream1.Count > 0 && Stream1.BaseLocal == PA.Expr.BaseLocal &&
               Stream1.IndexLocal == PA.Expr.IndexLocal && Stream1.Shift == PA.Expr.Shift) {
      TargetStream = &Stream1;
    }
    if (TargetStream == nullptr) {
      Span.ElidedAlignCount = 0;
#if defined(WAFEX_H3_NEARBY_PAIR) && defined(WAFEX_SNAPSHOT_COMPILER)
      H3Finish(2); // alignment cannot be assigned to a stream
#endif
      return std::nullopt;
    }
    const uint32_t AlignMask = PA.Align - 1u;
    if ((static_cast<uint32_t>(PA.Expr.Offset - TargetStream->Low) & AlignMask) != 0) {
      Span.ElidedAlignCount = 0;
#if defined(WAFEX_H3_NEARBY_PAIR) && defined(WAFEX_SNAPSHOT_COMPILER)
      H3Finish(2); // alignment displacement mismatch
#endif
      return std::nullopt;
    }
    TargetStream->RequiredAlign = std::max(TargetStream->RequiredAlign, PA.Align);
    Span.ElidedAlignNodes[Span.ElidedAlignCount++] = PA.Node;
  }

  // H1-w295a / H2-w380: If an OP_WASMCHECKALIGNMENT immediately preceding First
  // (zero intervening writes) already trapped #GP for Stream0 or Stream1's
  // alignment, skip the duplicate EmitStreamAlignCheck() in Emit64BitSpanProbe.
  auto TryElidePriorAlign = [&](Planned64BitSpanStream& Stream) {
    if (Stream.Count == 0 || Stream.RequiredAlign <= 1 || PriorAlignCount == 0) {
      return;
    }
    for (uint32_t I = 0; I < PriorAlignCount; ++I) {
      const auto& PA = PriorAligns[I];
      if (PA.Align < Stream.RequiredAlign || !PA.Expr.Valid()) {
        continue;
      }
      if (PA.Expr.BaseLocal == Stream.BaseLocal &&
          PA.Expr.IndexLocal == Stream.IndexLocal &&
          PA.Expr.Shift == Stream.Shift &&
          (static_cast<uint32_t>(PA.Expr.Offset - Stream.Low) & (Stream.RequiredAlign - 1u)) == 0) {
        Stream.RequiredAlign = 0;
        break;
      }
    }
  };
  TryElidePriorAlign(Stream0);
  TryElidePriorAlign(Stream1);

  Span.Next = 0;
  Span.Count = Count;
  Span.WriteMask = WriteMask;
  Span.StreamMask = StreamMask;
  Span.VectorMask = VectorMask;
  Span.LastNode = LastMemNode;
  Span.Mode = LoweringContext::MemorySpan::EmitMode::PerOp;
  for (uint32_t I = 0; I < Count; ++I) {
    Span.Offsets[I] -= (StreamMask & (1U << I)) ? Stream1.Low : Stream0.Low;
  }
#if defined(WAFEX_H3_NEARBY_PAIR) && defined(WAFEX_SNAPSHOT_COMPILER)
  H3Finish(3); // plan accepted
#endif
#if defined(WAFEX_H3_AFFINE_READ) && defined(WAFEX_SNAPSHOT_COMPILER)
  // Count only a completed plan after the normal stream, range and
  // alignment checks, not an address candidate returned by the replay.
  if (AffineSecondUsed && Count == 2 && Stream0.Count == 2 && Stream1.Count == 0 &&
      WriteMask == 0 && VectorMask == 0) ++H3AffineAccepted;
#endif
  return Planned64BitSpan {Stream0, Stream1};
}

void Emit64BitSpanProbe(LoweringContext& Context, const Planned64BitSpan& Plan, std::optional<uint32_t> SlowBranchDepth) {
  auto& Fn = Context.Function;
  Require(Context.HasHoistedPageCache, "Wasm64 memory span requires hoisted PageCache locals");
  auto EmitStreamProbe = [&](const Planned64BitSpanStream& S, uint32_t DestLocal) {
    const uint32_t BaseLocal = S.BaseLocal != UINT32_MAX ? S.BaseLocal : LocalForRegister(S.Base);
    const uint32_t IndexLocal =
      S.IndexLocal != UINT32_MAX ? S.IndexLocal : (!S.Index.IsInvalid() ? LocalForRegister(S.Index) : UINT32_MAX);
    auto EmitSpanAddr = [&]() {
      Fn.LocalGet(BaseLocal);
      if (IndexLocal != UINT32_MAX) {
        Fn.LocalGet(IndexLocal);
        if (S.Shift != 0) {
          Fn.I64Const(S.Shift);
          Fn.I64Shl();
        }
        Fn.I64Add();
      }
      if (S.Low != 0) {
        Fn.I64Const(S.Low);
        Fn.I64Add();
      }
    };
    const uint32_t MaxOffset = WasmMemoryPageSize - static_cast<uint32_t>(S.High - S.Low);
    auto EmitStreamAlignCheck = [&]() {
      if (S.RequiredAlign > 1 && SlowBranchDepth.has_value()) {
        Fn.LocalGet(WasmMemFastAddrLocal);
        Fn.I32WrapI64();
        Fn.I32Const(static_cast<int32_t>(S.RequiredAlign - 1u));
        Fn.I32And();
        Require(Fn.BrIfUnlikely(Fn.CurrentControlDepth() - *SlowBranchDepth),
                "Wasm64 span alignment check could not branch to slow arm");
      }
    };
    const bool CanTrackSpanProof =
      SlowBranchDepth.has_value() && IndexLocal == UINT32_MAX && S.Index.IsInvalid() &&
      !S.Base.IsInvalid() && S.Base.Raw != 0 && S.High > S.Low;
    if (Context.HasMruPageCache && CanTrackSpanProof) {
      const bool Hit1 = Context.VerifiedSpanValid &&
                        Context.VerifiedSpanBaseLocal == BaseLocal &&
                        (!S.HasWrite || Context.VerifiedSpanHasWrite) &&
                        S.Low >= Context.VerifiedSpanLow && S.High <= Context.VerifiedSpanHigh;
      const bool Hit2 = !Hit1 && Context.VerifiedSpan2Valid &&
                        Context.VerifiedSpan2BaseLocal == BaseLocal &&
                        (!S.HasWrite || Context.VerifiedSpan2HasWrite) &&
                        S.Low >= Context.VerifiedSpan2Low && S.High <= Context.VerifiedSpan2High;
      if (Hit1 || Hit2) {
        // H3-w276 / H3-w293: Sub-span is contained within verified slot 1 or 2
        // with equal-or-stronger permission. Skip redundant i64.le_u + Probe*Span.
        EmitSpanAddr();
        Fn.LocalTee(WasmMemFastAddrLocal);
        EmitStreamAlignCheck();
        Fn.LocalGet(Hit1 ? Context.VerifiedSpanDeltaLocal : Context.VerifiedSpan2DeltaLocal);
        Fn.I64Add();
        Fn.LocalSet(DestLocal);
        return;
      }
    }
    const bool IsPureStore = S.HasWrite && !S.HasRead;
    // Z2 W348: Inline write-only span probe for strictly pure-store-only hoistFastMem
    // spans (zero reads through this span). ExternalGuestMemory.cpp:66 caches pure
    // stores with Perms=2 (Read bit 0 clear), causing ProbeWriteSpan ((Perms&3)==3)
    // to miss 100% even on C54. RMW spans (HasRead && HasWrite) stay on strict RW
    // ProbeWriteSpan untouched; zero GuestIRCompiler.cpp or ABI/import changes.
    auto EmitWriteOnlySpanCheck = [&](uint32_t AddrLocal, uint32_t OutLocal) {
      constexpr uint32_t Entries = offsetof(WasmMemoryPageCache, Entries);
      constexpr uint32_t Scale = 5;
      constexpr uint32_t Unit = 1u << Scale;
      constexpr uint64_t EpochMask = UINT64_C(0xffffffff00000000);
      constexpr uint32_t PermRead = 1u;
      constexpr uint32_t PermWrite = 2u;
      static_assert(sizeof(WasmMemoryPageCacheEntry) == Unit);
      static_assert(offsetof(WasmMemoryPageCacheEntry, EntryEpoch) ==
                    offsetof(WasmMemoryPageCacheEntry, Perms) + sizeof(uint32_t));
      auto EmitCore = [&](uint32_t MissBranchDepth) {
        Fn.LocalGet(WasmPageCacheLocal);
        Fn.I64Eqz();
        Require(Fn.BrIfUnlikely(MissBranchDepth), "Wasm64 pure-store span null cache");

        Fn.LocalGet(AddrLocal);
        Fn.I64Const(WasmMemoryPageShift - Scale);
        Fn.I64ShrU();
        Fn.LocalGet(AddrLocal);
        Fn.I64Const(WasmMemoryPageShift + WasmMemoryPageCache::MixShift - Scale);
        Fn.I64ShrU();
        Fn.I64Xor();
        Fn.I64Const(static_cast<int64_t>((WasmMemoryPageCacheSize - 1) * Unit));
        Fn.I64And();
        Fn.LocalGet(WasmPageCacheLocal);
        Fn.I64Add();
        Fn.LocalTee(OutLocal);
        Require(Fn.I64Load(Entries + offsetof(WasmMemoryPageCacheEntry, Perms)),
                "Wasm64 pure-store span load perms");
        Fn.I64Const(static_cast<int64_t>(EpochMask | PermWrite));
        Fn.I64And();
        Fn.LocalGet(WasmMemorySeqReadTagLocal);
        Fn.I64Const(static_cast<int64_t>(PermRead ^ PermWrite));
        Fn.I64Xor();
        Fn.I64Ne();
        Require(Fn.BrIfUnlikely(MissBranchDepth), "Wasm64 pure-store span write-perm/epoch miss");

        Fn.LocalGet(AddrLocal);
        Fn.LocalGet(OutLocal);
        Require(Fn.I64Load(Entries + offsetof(WasmMemoryPageCacheEntry, GuestPage)),
                "Wasm64 pure-store span load GuestPage");
        Fn.I64Sub();
        Fn.I64Const(static_cast<int64_t>(MaxOffset));
        Fn.I64GtU();
        Require(Fn.BrIfUnlikely(MissBranchDepth), "Wasm64 pure-store span page/span miss");

        Fn.LocalGet(AddrLocal);
        Fn.LocalGet(OutLocal);
        Require(Fn.I64Load(Entries + offsetof(WasmMemoryPageCacheEntry, HostDelta)),
                "Wasm64 pure-store span load HostDelta");
        Fn.I64Add();
        Fn.LocalSet(OutLocal);
      };
      if (SlowBranchDepth.has_value()) {
        EmitCore(Fn.CurrentControlDepth() - *SlowBranchDepth);
      } else {
        Fn.Block();
          Fn.Block();
            EmitCore(0);
            Fn.Br(1);
          Fn.End();
          Fn.I64Const(0);
          Fn.LocalSet(OutLocal);
        Fn.End();
      }
    };
    if (Context.HasMruPageCache) {
      EmitSpanAddr();
      Fn.LocalTee(WasmMemFastAddrLocal);
      EmitStreamAlignCheck();
      if (S.HasWrite) {
        const auto [WritePageLocal, WriteDeltaLocal] = Context.HasMultiPageBucketMru
          ? LoweringContext::GetBucketWriteMruLocals(
              static_cast<uint32_t>((static_cast<uint64_t>(static_cast<int64_t>(S.Low)) >> WasmMemoryPageShift) & 3u))
          : Context.GetWriteMruLocals(BaseLocal);
        if (IsPureStore) {
          Fn.LocalGet(WritePageLocal);
          Fn.I64Sub();
          Fn.I64Const(static_cast<int64_t>(MaxOffset));
          Fn.I64LeU();
          Fn.IfLikely();
            Fn.LocalGet(WasmMemFastAddrLocal);
            Fn.LocalGet(WriteDeltaLocal);
            Fn.I64Add();
            Fn.LocalSet(DestLocal);
          Fn.Else();
            EmitWriteOnlySpanCheck(WasmMemFastAddrLocal, DestLocal);
            if (SlowBranchDepth.has_value()) {
              Fn.LocalGet(WasmMemFastAddrLocal);
              Fn.I64Const(std::bit_cast<int64_t>(~WasmMemoryPageMask));
              Fn.I64And();
              Fn.LocalSet(WritePageLocal);
              Fn.LocalGet(DestLocal);
              Fn.LocalGet(WasmMemFastAddrLocal);
              Fn.I64Sub();
              Fn.LocalSet(WriteDeltaLocal);
            } else {
              Fn.LocalGet(DestLocal);
              Fn.I64Eqz();
              Fn.I32Eqz();
              Fn.IfLikely();
                Fn.LocalGet(WasmMemFastAddrLocal);
                Fn.I64Const(std::bit_cast<int64_t>(~WasmMemoryPageMask));
                Fn.I64And();
                Fn.LocalSet(WritePageLocal);
                Fn.LocalGet(DestLocal);
                Fn.LocalGet(WasmMemFastAddrLocal);
                Fn.I64Sub();
                Fn.LocalSet(WriteDeltaLocal);
              Fn.End();
            }
          Fn.End();
        } else {
          // Z2 W374: Mixed RW span (S.HasWrite && S.HasRead) requires Perms&3 == 3.
          // WasmMruWrite* may hold a W-only (Perms=2) page from a pure-store probe,
          // so consume the stacked WasmMemFastAddrLocal via strict RW ProbeWriteSpan.
          Fn.I64Const(static_cast<int64_t>(MaxOffset));
          Fn.LocalGet(WasmPageCacheLocal);
          Fn.LocalGet(WasmMemorySeqReadTagLocal);
          Context.FastMem->EmitCall(Fn, WasmFastMemKind::ProbeWriteSpan, 0);
          Fn.LocalTee(DestLocal);
          Fn.I64Eqz();
          if (SlowBranchDepth.has_value()) {
            Require(Fn.BrIfUnlikely(Fn.CurrentControlDepth() - *SlowBranchDepth),
                    "Wasm64 span write probe could not branch to slow arm");
            Fn.LocalGet(WasmMemFastAddrLocal);
            Fn.I64Const(std::bit_cast<int64_t>(~WasmMemoryPageMask));
            Fn.I64And();
            Fn.LocalSet(WritePageLocal);
            Fn.LocalGet(DestLocal);
            Fn.LocalGet(WasmMemFastAddrLocal);
            Fn.I64Sub();
            Fn.LocalSet(WriteDeltaLocal);
          } else {
            Fn.I32Eqz();
            Fn.IfLikely();
              Fn.LocalGet(WasmMemFastAddrLocal);
              Fn.I64Const(std::bit_cast<int64_t>(~WasmMemoryPageMask));
              Fn.I64And();
              Fn.LocalSet(WritePageLocal);
              Fn.LocalGet(DestLocal);
              Fn.LocalGet(WasmMemFastAddrLocal);
              Fn.I64Sub();
              Fn.LocalSet(WriteDeltaLocal);
            Fn.End();
          }
        }
        // Invalidate any proof backed by WriteDeltaLocal BEFORE promoting
        // VerifiedSpan -> VerifiedSpan2. Distinct bases share the same write
        // MRU delta slot, so promoting after a delta refresh would otherwise
        // leave VerifiedSpan2 pointing at another base's host delta.
        Context.InvalidateVerifiedSpansForDelta(WriteDeltaLocal);
        // Z2 W374: Never record a W-only pure-store proof in VerifiedSpan (which has no HasRead bit
        // and would let subsequent reads/RMWs skip Perms&1 checks); invalidate stale slots instead.
        if (CanTrackSpanProof && !IsPureStore) {
          if (Context.VerifiedSpanValid && Context.VerifiedSpanBaseLocal != BaseLocal) {
            Context.VerifiedSpan2Valid = true;
            Context.VerifiedSpan2HasWrite = Context.VerifiedSpanHasWrite;
            Context.VerifiedSpan2BaseLocal = Context.VerifiedSpanBaseLocal;
            Context.VerifiedSpan2BaseRaw = Context.VerifiedSpanBaseRaw;
            Context.VerifiedSpan2DeltaLocal = Context.VerifiedSpanDeltaLocal;
            Context.VerifiedSpan2Low = Context.VerifiedSpanLow;
            Context.VerifiedSpan2High = Context.VerifiedSpanHigh;
          }
          Context.VerifiedSpanValid = true;
          Context.VerifiedSpanHasWrite = true;
          Context.VerifiedSpanBaseLocal = BaseLocal;
          Context.VerifiedSpanBaseRaw = S.Base.Raw;
          Context.VerifiedSpanDeltaLocal = WriteDeltaLocal;
          Context.VerifiedSpanLow = S.Low;
          Context.VerifiedSpanHigh = S.High;
        }
      } else if (Context.HasMultiPageBucketMru) {
        const uint32_t Bucket =
          static_cast<uint32_t>((static_cast<uint64_t>(static_cast<int64_t>(S.Low)) >> WasmMemoryPageShift) & 3u);
        const auto [BucketPageLocal, BucketDeltaLocal] = LoweringContext::GetBucketReadMruLocals(Bucket);
        Fn.LocalGet(BucketPageLocal);
        Fn.I64Sub();
        Fn.I64Const(static_cast<int64_t>(MaxOffset));
        Fn.I64LeU();
        Fn.IfLikely();
          Fn.LocalGet(WasmMemFastAddrLocal);
          Fn.LocalGet(BucketDeltaLocal);
          Fn.I64Add();
          Fn.LocalSet(DestLocal);
        Fn.Else();
          Fn.LocalGet(WasmMemFastAddrLocal);
          Fn.I64Const(static_cast<int64_t>(MaxOffset));
          Fn.LocalGet(WasmPageCacheLocal);
          Fn.LocalGet(WasmMemorySeqReadTagLocal);
          Context.FastMem->EmitCall(Fn, WasmFastMemKind::ProbeReadSpan, 0);
          Fn.LocalTee(DestLocal);
          Fn.I64Eqz();
          if (SlowBranchDepth.has_value()) {
            Require(Fn.BrIfUnlikely(Fn.CurrentControlDepth() - *SlowBranchDepth),
                    "Wasm64 span bucket read probe could not branch to slow arm");
            Fn.LocalGet(WasmMemFastAddrLocal);
            Fn.I64Const(std::bit_cast<int64_t>(~WasmMemoryPageMask));
            Fn.I64And();
            Fn.LocalSet(BucketPageLocal);
            Fn.LocalGet(DestLocal);
            Fn.LocalGet(WasmMemFastAddrLocal);
            Fn.I64Sub();
            Fn.LocalSet(BucketDeltaLocal);
          } else {
            Fn.I32Eqz();
            Fn.IfLikely();
              Fn.LocalGet(WasmMemFastAddrLocal);
              Fn.I64Const(std::bit_cast<int64_t>(~WasmMemoryPageMask));
              Fn.I64And();
              Fn.LocalSet(BucketPageLocal);
              Fn.LocalGet(DestLocal);
              Fn.LocalGet(WasmMemFastAddrLocal);
              Fn.I64Sub();
              Fn.LocalSet(BucketDeltaLocal);
            Fn.End();
          }
        Fn.End();
        // Invalidate any proof backed by BucketDeltaLocal BEFORE promoting
        // VerifiedSpan -> VerifiedSpan2. Distinct bases with equal (Low>>12)&3
        // share the same bucket MRU delta slot.
        Context.InvalidateVerifiedSpansForDelta(BucketDeltaLocal);
        if (CanTrackSpanProof) {
          // H3-w301: Mirror Write-path 2-slot eviction on HasMultiPageBucketMru reads.
          if (Context.VerifiedSpanValid && Context.VerifiedSpanBaseLocal != BaseLocal) {
            Context.VerifiedSpan2Valid = true;
            Context.VerifiedSpan2HasWrite = Context.VerifiedSpanHasWrite;
            Context.VerifiedSpan2BaseLocal = Context.VerifiedSpanBaseLocal;
            Context.VerifiedSpan2BaseRaw = Context.VerifiedSpanBaseRaw;
            Context.VerifiedSpan2DeltaLocal = Context.VerifiedSpanDeltaLocal;
            Context.VerifiedSpan2Low = Context.VerifiedSpanLow;
            Context.VerifiedSpan2High = Context.VerifiedSpanHigh;
          }
          Context.VerifiedSpanValid = true;
          Context.VerifiedSpanHasWrite = false;
          Context.VerifiedSpanBaseLocal = BaseLocal;
          Context.VerifiedSpanBaseRaw = S.Base.Raw;
          Context.VerifiedSpanDeltaLocal = BucketDeltaLocal;
          Context.VerifiedSpanLow = S.Low;
          Context.VerifiedSpanHigh = S.High;
        }
      } else {
        const bool FallbackPreferWrite =
          BaseLocal == (WasmFixedRegisterLocalBase + FEXCore::X86State::REG_RBP) ||
          BaseLocal == (WasmFixedRegisterLocalBase + FEXCore::X86State::REG_RSP);
        uint32_t FirstPageLocal = 0, FirstDeltaLocal = 0, SecondPageLocal = 0, SecondDeltaLocal = 0;
        const bool DirectQuadSlot =
          Context.IsQuadReadMruBase(BaseLocal) && !Context.IsStoreBaseLocal(BaseLocal) && !FallbackPreferWrite;
        Context.GetReadMruLocals(BaseLocal, FallbackPreferWrite,
                                 FirstPageLocal, FirstDeltaLocal, SecondPageLocal, SecondDeltaLocal);

        Fn.LocalGet(FirstPageLocal);
        Fn.I64Sub();
        Fn.I64Const(static_cast<int64_t>(MaxOffset));
        Fn.I64LeU();
        Fn.If();
          Fn.LocalGet(WasmMemFastAddrLocal);
          Fn.LocalGet(FirstDeltaLocal);
          Fn.I64Add();
          Fn.LocalSet(DestLocal);
        Fn.Else();
          if (!DirectQuadSlot) {
            Fn.LocalGet(WasmMemFastAddrLocal);
            Fn.LocalGet(SecondPageLocal);
            Fn.I64Sub();
            Fn.I64Const(static_cast<int64_t>(MaxOffset));
            Fn.I64LeU();
            Fn.IfLikely();
              Fn.LocalGet(WasmMemFastAddrLocal);
              Fn.LocalGet(SecondDeltaLocal);
              Fn.I64Add();
              Fn.LocalSet(DestLocal);
            Fn.Else();
          }
            if (Context.SystemImports != nullptr && !Context.SystemImports->DirectFlatGuestMemory) {
              // Z3-w275: Inline hash-TLB read span refill (used by libc __strlen_sse2 0xc1810
              // and scalar/vector read spans). Eliminates out-of-line ProbeReadSpan call and
              // `hostPtr - va` undo; preserves exact MaxOffset, Read=1/epoch, null cache, and
              // strict RW=3 on ProbeWriteSpan (untouched).
              constexpr uint32_t Entries = offsetof(WasmMemoryPageCache, Entries);
              constexpr uint32_t EntryGuestPage = Entries + offsetof(WasmMemoryPageCacheEntry, GuestPage);
              constexpr uint32_t EntryPerms = Entries + offsetof(WasmMemoryPageCacheEntry, Perms);
              constexpr uint32_t EntryHostDelta = Entries + offsetof(WasmMemoryPageCacheEntry, HostDelta);
              constexpr uint32_t Scale = 5;
              constexpr uint32_t Unit = 1u << Scale;
              constexpr uint32_t IndexMask = (WasmMemoryPageCacheSize - 1) * Unit;
              constexpr uint64_t EpochAndReadMask = UINT64_C(0xffffffff00000000) | WasmGuestAddressSpace::Read;
              static_assert(sizeof(WasmMemoryPageCacheEntry) == Unit);
              static_assert(WasmGuestAddressSpace::Read == 1);
              static_assert(offsetof(WasmMemoryPageCacheEntry, EntryEpoch) ==
                            offsetof(WasmMemoryPageCacheEntry, Perms) + sizeof(uint32_t));
              const bool IsW32 = Context.SystemImports->UseMem32Table32;
              const uint32_t EntryLocal = IsW32 ? WasmMemFastPtr32Local : WasmMemFastPtrLocal;

              Require(Fn.Block(), "Z3-w275 inline span read TLB done block");
              Require(Fn.Block(), "Z3-w275 inline span read TLB miss block");
              Fn.LocalGet(WasmPageCacheLocal);
              Fn.I64Eqz();
              Require(Fn.BrIfUnlikely(0), "Z3-w275 inline span read TLB null cache");

              Fn.LocalGet(WasmPageCacheLocal);
              Fn.LocalGet(WasmMemFastAddrLocal);
              Fn.I64Const(WasmMemoryPageShift - Scale);
              Fn.I64ShrU();
              Fn.LocalGet(WasmMemFastAddrLocal);
              Fn.I64Const(WasmMemoryPageShift + WasmMemoryPageCache::MixShift - Scale);
              Fn.I64ShrU();
              Fn.I64Xor();
              Fn.I64Const(static_cast<int64_t>(IndexMask));
              Fn.I64And();
              Fn.I64Add();
              if (IsW32) {
                Fn.I32WrapI64();
                Fn.LocalTee(EntryLocal);
                Fn.SetAddressMode(CodeEmitter::ModuleConfig {
                    CodeEmitter::TableIndexWidth::I32,
                    CodeEmitter::MemoryAddressWidth::I64});
              } else {
                Fn.LocalTee(EntryLocal);
              }
              Require(Fn.I64Load(EntryPerms, 3), "Z3-w275 inline span read TLB load perms");
              Fn.I64Const(std::bit_cast<int64_t>(EpochAndReadMask));
              Fn.I64And();
              Fn.LocalGet(WasmMemorySeqReadTagLocal);
              Fn.I64Ne();
              Require(Fn.BrIfUnlikely(0), "Z3-w275 inline span read TLB perm/epoch miss");

              Fn.LocalGet(WasmMemFastAddrLocal);
              Fn.LocalGet(EntryLocal);
              Require(Fn.I64Load(EntryGuestPage, 3), "Z3-w275 inline span read TLB load GuestPage");
              Fn.I64Sub();
              Fn.I64Const(static_cast<int64_t>(MaxOffset));
              Fn.I64GtU();
              Require(Fn.BrIfUnlikely(0), "Z3-w275 inline span read TLB page/width miss");

              if (!DirectQuadSlot) {
                Fn.LocalGet(WasmMruReadDeltaLocal);
                Fn.LocalSet(WasmMruRead2DeltaLocal);
              }
              Fn.LocalGet(EntryLocal);
              Require(Fn.I64Load(EntryHostDelta, 3), "Z3-w275 inline span read TLB load HostDelta");
              Fn.LocalTee(DirectQuadSlot ? FirstDeltaLocal : WasmMruReadDeltaLocal);
              Fn.LocalGet(WasmMemFastAddrLocal);
              Fn.I64Add();
              Fn.LocalSet(DestLocal);
              if (!DirectQuadSlot) {
                Fn.LocalGet(WasmMruReadPageLocal);
                Fn.LocalSet(WasmMruRead2PageLocal);
              }
              Fn.LocalGet(WasmMemFastAddrLocal);
              Fn.I64Const(std::bit_cast<int64_t>(~WasmMemoryPageMask));
              Fn.I64And();
              Fn.LocalSet(DirectQuadSlot ? FirstPageLocal : WasmMruReadPageLocal);
              Require(Fn.Br(1), "Z3-w275 inline span read TLB hit done");
              Fn.End(); // $miss
              if (IsW32) {
                Fn.SetAddressMode(CodeEmitter::ModuleConfig {
                    CodeEmitter::TableIndexWidth::I32,
                    CodeEmitter::MemoryAddressWidth::I32});
              }
              if (SlowBranchDepth.has_value()) {
                Require(Fn.Br(Fn.CurrentControlDepth() - *SlowBranchDepth),
                        "Z3-w275 inline span read TLB miss branch to slow arm");
              } else {
                Fn.I64Const(0);
                Fn.LocalSet(DestLocal);
              }
              Fn.End(); // $done
            } else {
              Fn.LocalGet(WasmMemFastAddrLocal);
              Fn.I64Const(static_cast<int64_t>(MaxOffset));
              Fn.LocalGet(WasmPageCacheLocal);
              Fn.LocalGet(WasmMemorySeqReadTagLocal);
              Context.FastMem->EmitCall(Fn, WasmFastMemKind::ProbeReadSpan, 0);
              Fn.LocalTee(DestLocal);
              Fn.I64Eqz();
              if (SlowBranchDepth.has_value()) {
                Require(Fn.BrIfUnlikely(Fn.CurrentControlDepth() - *SlowBranchDepth),
                        "Wasm64 span read probe could not branch to slow arm");
                if (!DirectQuadSlot) {
                  Fn.LocalGet(WasmMruReadPageLocal);
                  Fn.LocalSet(WasmMruRead2PageLocal);
                  Fn.LocalGet(WasmMruReadDeltaLocal);
                  Fn.LocalSet(WasmMruRead2DeltaLocal);
                }
                Fn.LocalGet(WasmMemFastAddrLocal);
                Fn.I64Const(std::bit_cast<int64_t>(~WasmMemoryPageMask));
                Fn.I64And();
                Fn.LocalSet(DirectQuadSlot ? FirstPageLocal : WasmMruReadPageLocal);
                Fn.LocalGet(DestLocal);
                Fn.LocalGet(WasmMemFastAddrLocal);
                Fn.I64Sub();
                Fn.LocalSet(DirectQuadSlot ? FirstDeltaLocal : WasmMruReadDeltaLocal);
              } else {
                Fn.I32Eqz();
                Fn.IfLikely();
                  if (!DirectQuadSlot) {
                    Fn.LocalGet(WasmMruReadPageLocal);
                    Fn.LocalSet(WasmMruRead2PageLocal);
                    Fn.LocalGet(WasmMruReadDeltaLocal);
                    Fn.LocalSet(WasmMruRead2DeltaLocal);
                  }
                  Fn.LocalGet(WasmMemFastAddrLocal);
                  Fn.I64Const(std::bit_cast<int64_t>(~WasmMemoryPageMask));
                  Fn.I64And();
                  Fn.LocalSet(DirectQuadSlot ? FirstPageLocal : WasmMruReadPageLocal);
                  Fn.LocalGet(DestLocal);
                  Fn.LocalGet(WasmMemFastAddrLocal);
                  Fn.I64Sub();
                  Fn.LocalSet(DirectQuadSlot ? FirstDeltaLocal : WasmMruReadDeltaLocal);
                Fn.End();
              }
            }
          if (!DirectQuadSlot) {
            Fn.End();
          }
        Fn.End();
        const uint32_t UpdatedReadDelta = DirectQuadSlot ? FirstDeltaLocal : WasmMruReadDeltaLocal;
        // H3-w301: Invalidate both VerifiedSpan slots when backing read delta changes.
        if (Context.VerifiedSpanValid &&
            (Context.VerifiedSpanDeltaLocal == UpdatedReadDelta ||
             (!DirectQuadSlot && Context.VerifiedSpanDeltaLocal == WasmMruRead2DeltaLocal))) {
          Context.VerifiedSpanValid = false;
        }
        if (Context.VerifiedSpan2Valid &&
            (Context.VerifiedSpan2DeltaLocal == UpdatedReadDelta ||
             (!DirectQuadSlot && Context.VerifiedSpan2DeltaLocal == WasmMruRead2DeltaLocal))) {
          Context.VerifiedSpan2Valid = false;
        }
      }
      return;
    }

    if (Context.HasHoistedStackPage && BaseLocal == Context.StackBaseLocal && IndexLocal == UINT32_MAX) {
      EmitSpanAddr();
      Fn.LocalTee(WasmMemFastAddrLocal);
      EmitStreamAlignCheck();
      Fn.LocalGet(WasmStackGuestPageLocal);
      Fn.I64Sub();
      Fn.I64Const(static_cast<int64_t>(MaxOffset));
      Fn.I64LeU();
      Fn.IfLikely();
        Fn.LocalGet(WasmMemFastAddrLocal);
        Fn.LocalGet(WasmStackHostDeltaLocal);
        Fn.I64Add();
        Fn.LocalSet(DestLocal);
      Fn.Else();
        if (IsPureStore) {
          EmitWriteOnlySpanCheck(WasmMemFastAddrLocal, DestLocal);
        } else {
          Fn.LocalGet(WasmMemFastAddrLocal);
          Fn.I64Const(static_cast<int64_t>(MaxOffset));
          Fn.LocalGet(WasmPageCacheLocal);
          Fn.LocalGet(WasmMemorySeqReadTagLocal);
          Context.FastMem->EmitCall(Fn, S.HasWrite ? WasmFastMemKind::ProbeWriteSpan : WasmFastMemKind::ProbeReadSpan, 0);
          if (SlowBranchDepth.has_value()) {
            Fn.LocalTee(DestLocal);
            Fn.I64Eqz();
            Require(Fn.BrIfUnlikely(Fn.CurrentControlDepth() - *SlowBranchDepth),
                    "Wasm64 stack-page span probe could not branch to slow arm");
          } else {
            Fn.LocalSet(DestLocal);
          }
        }
      Fn.End();
      return;
    }

    EmitSpanAddr();
    if (S.RequiredAlign > 1 && SlowBranchDepth.has_value()) {
      if (IsPureStore) {
        Fn.LocalSet(WasmMemFastAddrLocal);
      } else {
        Fn.LocalTee(WasmMemFastAddrLocal);
      }
      EmitStreamAlignCheck();
    } else if (IsPureStore) {
      Fn.LocalSet(WasmMemFastAddrLocal);
    }
    if (IsPureStore) {
      EmitWriteOnlySpanCheck(WasmMemFastAddrLocal, DestLocal);
    } else {
      Fn.I64Const(MaxOffset);
      Fn.LocalGet(WasmPageCacheLocal);
      Fn.LocalGet(WasmMemorySeqReadTagLocal);
      Context.FastMem->EmitCall(Fn, S.HasWrite ? WasmFastMemKind::ProbeWriteSpan : WasmFastMemKind::ProbeReadSpan, 0);
      if (SlowBranchDepth.has_value()) {
        Fn.LocalTee(DestLocal);
        Fn.I64Eqz();
        Require(Fn.BrIfUnlikely(Fn.CurrentControlDepth() - *SlowBranchDepth),
                "Wasm64 fallback span probe could not branch to slow arm");
      } else {
        Fn.LocalSet(DestLocal);
      }
    }
  };

  EmitStreamProbe(Plan.Stream0, WasmMemFastPtrLocal);
  if (Plan.Stream1.Count > 0) {
    if (SlowBranchDepth.has_value()) {
      EmitStreamProbe(Plan.Stream1, WasmMemFastValLocal);
    } else {
      Fn.LocalGet(WasmMemFastPtrLocal);
      Fn.I64Eqz();
      Fn.I32Eqz();
      Fn.IfLikely();
        EmitStreamProbe(Plan.Stream1, WasmMemFastValLocal);
        Fn.LocalGet(WasmMemFastValLocal);
        Fn.I64Eqz();
        Fn.IfUnlikely();
          Fn.I64Const(0);
          Fn.LocalSet(WasmMemFastPtrLocal);
        Fn.End();
      Fn.End();
    }
  }
}

static void EmitSpanLoadFromStack(CodeEmitter::FunctionEmitter& Fn, uint32_t Offset, IR::OpSize Size) {
  switch (ScalarSize(Size)) {
  case 1: Require(Fn.I64Load8U(Offset, 0), "Wasm64 span load8"); break;
  case 2: Require(Fn.I64Load16U(Offset, 0), "Wasm64 span load16"); break;
  case 4: Require(Fn.I64Load32U(Offset, 0), "Wasm64 span load32"); break;
  case 8: Require(Fn.I64Load(Offset, 0), "Wasm64 span load64"); break;
  }
}

static void EmitSpanLoad(CodeEmitter::FunctionEmitter& Fn, uint32_t HostPtrLocal, uint32_t Offset, IR::OpSize Size) {
  Fn.LocalGet(HostPtrLocal);
  EmitSpanLoadFromStack(Fn, Offset, Size);
}

static void EmitSpanStoreOp(CodeEmitter::FunctionEmitter& Fn, uint32_t Offset, IR::OpSize Size) {
  switch (ScalarSize(Size)) {
  case 1: Require(Fn.I64Store8(Offset, 0), "Wasm64 span store8"); break;
  case 2: Require(Fn.I64Store16(Offset, 0), "Wasm64 span store16"); break;
  case 4: Require(Fn.I64Store32(Offset, 0), "Wasm64 span store32"); break;
  case 8: Require(Fn.I64Store(Offset, 0), "Wasm64 span store64"); break;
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
      GuestAddressSize != IR::OpSize::i64Bit && Class == IR::RegClass::GPR && Destination &&
      (IROp->Op == IR::OP_WASMLOADMEM || IROp->Op == IR::OP_WASMLOADMEMTSO) &&
      (IROp->Size == IR::OpSize::i8Bit || IROp->Size == IR::OpSize::i16Bit || IROp->Size == IR::OpSize::i32Bit)) {
    BeginFlatSpan(*this, CodeNode);
  }
  if (Span.Next < Span.Count) {
    Require(!Span.NextIsStore() && Destination.has_value(), "Wasm64 span lost its load");
    const bool IsVec = Span.NextIsVector();
    Require(IsVec ? (Class == IR::RegClass::FPR && IROp->Size == IR::OpSize::i128Bit)
                  : (Class == IR::RegClass::GPR),
            "Wasm64 span load class/width mismatch");
    const uint32_t HostPtrLocal = Span.NextUsesSecondStream() ? WasmMemFastValLocal : WasmMemFastPtrLocal;
    const uint32_t Disp = Span.Offsets[Span.Next++];
    auto EmitSlow = [&]() {
      EmitMemoryAddress(Function, IR, Addr, Offset, OffsetType, OffsetScale, GuestEntry);
      if (IsVec) {
        EmitGuestMemoryVectorLoad(*this, IROp->Size, 0, !HasMruPageCache);
      } else {
        EmitGuestMemoryLoad(*this, IROp->Size, nullptr, 0, !HasMruPageCache);
      }
      Function.LocalSet(*Destination);
    };
    auto EmitFast = [&]() {
      // C1-w155: in w32 EmitMode::Fast, reuse pre-wrapped Stream0 hostPtr32 (0 wraps per load).
      const bool UsePtr32 = (HostPtrLocal == WasmMemFastPtrLocal) && Span.Stream0Ptr32Valid;
      if (UsePtr32) {
        Function.SetAddressMode(CodeEmitter::ModuleConfig {
            CodeEmitter::TableIndexWidth::I32,
            CodeEmitter::MemoryAddressWidth::I64});
      }
      if (IsVec) {
        Function.LocalGet(UsePtr32 ? WasmMemFastPtr32Local : HostPtrLocal);
        Require(Function.V128Load(Disp, 0), "Wasm64 span vector load128");
      } else {
        EmitSpanLoad(Function, UsePtr32 ? WasmMemFastPtr32Local : HostPtrLocal, Disp, IROp->Size);
      }
      if (UsePtr32) {
        Function.SetAddressMode(CodeEmitter::ModuleConfig {
            CodeEmitter::TableIndexWidth::I32,
            CodeEmitter::MemoryAddressWidth::I32});
      }
      Function.LocalSet(*Destination);
    };
    if (Span.Mode == MemorySpan::EmitMode::Fast) {
      EmitFast();
    } else if (Span.Mode == MemorySpan::EmitMode::Slow) {
      EmitSlow();
    } else {
      // Keep loads at their original RIP. A zero result stays zero throughout
      // the group, even if a miss callback refills the cache or remaps a page.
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
  if (!HasHoistedStackPage && !HasMruPageCache && ReadOnlyMemory.TranslatePage == nullptr &&
      TryExtractFlatConstOffset(*this, Offset, OffsetType, OffsetScale, FlatDisp)) {
    EmitValue(Function, IR, Addr, GuestEntry);
    if (Class == IR::RegClass::GPR) {
      EmitGuestMemoryLoad(*this, IROp->Size, nullptr, FlatDisp);
    } else {
      const uint32_t AccessBytes = MemoryVectorAccessBytes(IROp->Size);
      Require(!IsTSO || AccessBytes <= sizeof(uint64_t), "Wasm64 FPR TSO loads support only scalar i8/i16/i32/i64");
      EmitGuestMemoryVectorLoad(*this, IROp->Size, FlatDisp);
    }
    if (Destination) {
      Function.LocalSet(*Destination);
    } else {
      Function.Drop();
    }
    return;
  }
  // Z3-w268: In a single-load MRU cold miss tail, WasmMemFastAddrLocal already holds the
  // missed guest VA from the hot branch right before `br $miss`, so skip re-emitting Addr.
  const bool ReuseMruMissAddr =
    Class == IR::RegClass::GPR && HasMruPageCache && FastMem &&
    GuestAddressSize == IR::OpSize::i64Bit && SystemImports != nullptr &&
    !SystemImports->DirectFlatGuestMemory && MruMissSkipL0Check &&
    !MruMissBreakDepth.has_value() && !HasHoistedStackPage &&
    ReadOnlyMemory.TranslatePage == nullptr;
  if (!ReuseMruMissAddr) {
    EmitMemoryAddress(Function, IR, Addr, Offset, OffsetType, OffsetScale, GuestEntry);
  }
  if (Class == IR::RegClass::GPR) {
    if (HasHoistedStackPage && GuestAddressSize == IR::OpSize::i64Bit) {
      const uint32_t BaseLocal = ResolveBaseLocal(Addr);
      const bool IsX86Stack = (StackBaseLocal == (WasmFixedRegisterLocalBase + FEXCore::X86State::REG_RSP));
      const bool IsStackBase =
        (BaseLocal == StackBaseLocal) ||
        (IsX86Stack && BaseLocal == (WasmFixedRegisterLocalBase + FEXCore::X86State::REG_RBP));
      if (IsStackBase) {
        const uint32_t AccessBytes = ScalarSize(IROp->Size);
        Function.LocalTee(WasmMemFastAddrLocal);
        Function.LocalGet(WasmStackGuestPageLocal);
        Function.I64Sub();
        Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - AccessBytes));
        Function.I64LeU();
        Function.IfLikely();
        Function.LocalGet(WasmMemFastAddrLocal);
        Function.LocalGet(WasmStackHostDeltaLocal);
        Function.I64Add();
        // Z3-w276: Load directly off stack to drop dead local.set + local.get WasmMemFastPtrLocal.
        EmitSpanLoadFromStack(Function, 0, IROp->Size);
        if (Destination) {
          Function.LocalSet(*Destination);
        } else {
          Function.Drop();
        }
        Function.Else();
        Function.LocalGet(WasmMemFastAddrLocal);
        EmitGuestMemoryLoad(*this, IROp->Size, nullptr, 0, !HasMruPageCache);
        if (Destination) {
          Function.LocalSet(*Destination);
        } else {
          Function.Drop();
        }
        Function.End();
        return;
      }
    }
    if (ReadOnlyMemory.TranslatePage != nullptr && ExtraCodePages != nullptr &&
        !CheckTF && GuestAddressSize == IR::OpSize::i64Bit) {
      if (const auto GuestPageOpt = TryResolveReadOnlyBasePage(Addr)) {
        uint64_t HostPage = 0;
        if (ReadOnlyMemory.TranslatePage(ReadOnlyMemory.UserData, *GuestPageOpt, &HostPage)) {
          if (std::find(ExtraCodePages->begin(), ExtraCodePages->end(), *GuestPageOpt) == ExtraCodePages->end()) {
            ExtraCodePages->push_back(*GuestPageOpt);
          }
          const uint32_t AccessBytes = ScalarSize(IROp->Size);
          Function.LocalTee(WasmMemFastAddrLocal);
          Function.I64Const(std::bit_cast<int64_t>(*GuestPageOpt));
          Function.I64Sub();
          Function.LocalTee(WasmMemFastPtrLocal);
          Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - AccessBytes));
          Function.I64LeU();
          Function.IfLikely();
          Function.LocalGet(WasmMemFastPtrLocal);
          switch (AccessBytes) {
          case 1: Require(Function.I64Load8U(HostPage, 0), "Wasm64 ro-page load8"); break;
          case 2: Require(Function.I64Load16U(HostPage, 0), "Wasm64 ro-page load16"); break;
          case 4: Require(Function.I64Load32U(HostPage, 0), "Wasm64 ro-page load32"); break;
          case 8: Require(Function.I64Load(HostPage, 0), "Wasm64 ro-page load64"); break;
          }
          if (Destination) {
            Function.LocalSet(*Destination);
          } else {
            Function.Drop();
          }
          Function.Else();
          Function.LocalGet(WasmMemFastAddrLocal);
          EmitGuestMemoryLoad(*this, IROp->Size, nullptr, 0, !HasMruPageCache);
          if (Destination) {
            Function.LocalSet(*Destination);
          } else {
            Function.Drop();
          }
          Function.End();
          return;
        }
      }
    }
    if (HasMruPageCache && FastMem && GuestAddressSize == IR::OpSize::i64Bit &&
        SystemImports != nullptr && !SystemImports->DirectFlatGuestMemory) {
      bool FallbackPreferWrite = false;
      if (!Addr.IsInvalid()) {
        const IR::PhysicalRegister Reg = Addr.IsImmediate() ? IR::PhysicalRegister(Addr) : IR::PhysicalRegister(IR.GetNode(Addr));
        FallbackPreferWrite = Reg.AsRegClass() == IR::RegClass::GPRFixed &&
                              (Reg.Reg == FEXCore::X86State::REG_RBP || Reg.Reg == FEXCore::X86State::REG_RSP);
      }
      uint32_t FirstPageLocal = 0, FirstDeltaLocal = 0, SecondPageLocal = 0, SecondDeltaLocal = 0;
      const uint32_t ReadBaseLocal = ResolveBaseLocal(Addr);
      const bool DirectQuadSlot =
        IsQuadReadMruBase(ReadBaseLocal) && !IsStoreBaseLocal(ReadBaseLocal) && !FallbackPreferWrite;
      GetReadMruLocals(ReadBaseLocal, FallbackPreferWrite,
                       FirstPageLocal, FirstDeltaLocal, SecondPageLocal, SecondDeltaLocal);

      const uint32_t AccessBytes = ScalarSize(IROp->Size);
      const bool IsW32 = SystemImports->UseMem32Table32;
      const bool SkipL0Check = MruMissSkipL0Check && !MruMissBreakDepth.has_value();

      auto EmitInlineMruTlbReadRefill = [&]() {
        // Z3-w261: Direct inline hash-TLB read refill on the MRU miss cold path.
        // Eliminates the out-of-line ProbeReadSpan call, eliminates the redundant
        // `hostPtr - va` undo (loads HostDelta directly), and preserves exact
        // cross-page (va - GuestPage > 4096 - AccessBytes), perm/epoch, null-cache,
        // and #PF slow-path semantics.
        constexpr uint32_t Entries = offsetof(WasmMemoryPageCache, Entries);
        constexpr uint32_t EntryGuestPage = Entries + offsetof(WasmMemoryPageCacheEntry, GuestPage);
        constexpr uint32_t EntryPerms = Entries + offsetof(WasmMemoryPageCacheEntry, Perms);
        constexpr uint32_t EntryHostDelta = Entries + offsetof(WasmMemoryPageCacheEntry, HostDelta);
        constexpr uint32_t Scale = 5;
        constexpr uint32_t Unit = 1u << Scale;
        constexpr uint32_t IndexMask = (WasmMemoryPageCacheSize - 1) * Unit;
        constexpr uint64_t EpochAndReadMask = UINT64_C(0xffffffff00000000) | WasmGuestAddressSpace::Read;
        static_assert(sizeof(WasmMemoryPageCacheEntry) == Unit);
        static_assert(WasmGuestAddressSpace::Read == 1);
        static_assert(offsetof(WasmMemoryPageCacheEntry, EntryEpoch) ==
                      offsetof(WasmMemoryPageCacheEntry, Perms) + sizeof(uint32_t));

        Require(Function.Block(), "Z3-w261 inline scalar TLB done block");
        Require(Function.Block(), "Z3-w261 inline scalar TLB miss block");

        Function.LocalGet(WasmPageCacheLocal);
        Function.I64Eqz();
        Require(Function.BrIfUnlikely(0), "Z3-w261 inline scalar TLB null cache");

        // EntryPtr = PageCache + (((va >> 7) ^ (va >> 21)) & 0x7ffe0)
        // Z3-w273: Keep the 12-op / 1-wrap i64 hash on w32 (replacing W269's 14-op /
        // 3-wrap i32 variant, which added +2 ops on every L0 MRU miss in ring16/ring512).
        Function.LocalGet(WasmPageCacheLocal);
        Function.LocalGet(WasmMemFastAddrLocal);
        Function.I64Const(WasmMemoryPageShift - Scale);
        Function.I64ShrU();
        Function.LocalGet(WasmMemFastAddrLocal);
        Function.I64Const(WasmMemoryPageShift + WasmMemoryPageCache::MixShift - Scale);
        Function.I64ShrU();
        Function.I64Xor();
        Function.I64Const(static_cast<int64_t>(IndexMask));
        Function.I64And();
        Function.I64Add();
        if (IsW32) {
          Function.I32WrapI64();
          Function.LocalTee(WasmMemFastPtr32Local);
          Function.SetAddressMode(CodeEmitter::ModuleConfig {
              CodeEmitter::TableIndexWidth::I32,
              CodeEmitter::MemoryAddressWidth::I64});
        } else {
          Function.LocalTee(WasmMemFastPtrLocal);
        }

        // Single 64-bit load checks both EntryEpoch and Read permission bit.
        Require(Function.I64Load(EntryPerms, 3), "Z3-w261 inline scalar TLB load perms");
        Function.I64Const(std::bit_cast<int64_t>(EpochAndReadMask));
        Function.I64And();
        Function.LocalGet(WasmMemorySeqReadTagLocal);
        Function.I64Ne();
        Require(Function.BrIfUnlikely(0), "Z3-w261 inline scalar TLB perm/epoch miss");

        // Unsigned subtract rejects va < GuestPage (incl. va < 4096) and cross-page offsets.
        // Z3-w273: Store register-only (va & -4096) instead of W270's entry.GuestPage
        // local.tee (avoids allocating an extra i64 local and avoids a load-use stall).
        const bool HasCachedPageMask =
          CachedPageBaseValid && CachedPageMaskScratch != UINT32_MAX &&
          Offset.IsInvalid() && !Addr.IsInvalid() && !Addr.IsImmediate() &&
          IR::PhysicalRegister(IR.GetNode(Addr)).Raw == CachedPageBaseRaw;
        Function.LocalGet(WasmMemFastAddrLocal);
        Function.LocalGet(IsW32 ? WasmMemFastPtr32Local : WasmMemFastPtrLocal);
        Require(Function.I64Load(EntryGuestPage, 3), "Z3-w261 inline scalar TLB load GuestPage");
        Function.I64Sub();
        Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - AccessBytes));
        Function.I64GtU();
        Require(Function.BrIfUnlikely(0), "Z3-w261 inline scalar TLB page/width miss");

        // TLB hit: update L0 MRU using loaded HostDelta directly (no `hostPtr - va` undo).
        // Z3-w274: Issue HostDelta load + guest load BEFORE updating page MRU locals
        // (6 ops), hiding MRU bookkeeping under the guest load latency on ring16/ring512.
        const uint32_t TargetPageLocal = DirectQuadSlot ? FirstPageLocal : WasmMruReadPageLocal;
        const uint32_t TargetDeltaLocal = DirectQuadSlot ? FirstDeltaLocal : WasmMruReadDeltaLocal;
        if (!DirectQuadSlot) {
          Function.LocalGet(WasmMruReadDeltaLocal);
          Function.LocalSet(WasmMruRead2DeltaLocal);
        }
        Function.LocalGet(IsW32 ? WasmMemFastPtr32Local : WasmMemFastPtrLocal);
        Require(Function.I64Load(EntryHostDelta, 3), "Z3-w261 inline scalar TLB load HostDelta");
        Function.LocalTee(TargetDeltaLocal);
        Function.LocalGet(WasmMemFastAddrLocal);
        Function.I64Add();
        if (IsW32) {
          Function.I32WrapI64();
          // Z3-w269: Load directly off stack to drop dead local.tee WasmMemFastPtr32Local.
          EmitSpanLoadFromStack(Function, 0, IROp->Size);
          Function.SetAddressMode(CodeEmitter::ModuleConfig {
              CodeEmitter::TableIndexWidth::I32,
              CodeEmitter::MemoryAddressWidth::I32});
        } else {
          // Z3-w269: Load directly off stack to drop dead local.tee WasmMemFastPtrLocal.
          EmitSpanLoadFromStack(Function, 0, IROp->Size);
        }
        if (Destination) {
          Function.LocalSet(*Destination);
        } else {
          Function.Drop();
        }
        if (!DirectQuadSlot) {
          Function.LocalGet(WasmMruReadPageLocal);
          Function.LocalSet(WasmMruRead2PageLocal);
          InvalidateVerifiedSpansForDelta(WasmMruRead2DeltaLocal);
        }
        InvalidateVerifiedSpansForDelta(TargetDeltaLocal);
        if (HasCachedPageMask) {
          Function.LocalGet(CachedPageMaskScratch);
          Function.LocalSet(TargetPageLocal);
        } else {
          Function.LocalGet(WasmMemFastAddrLocal);
          Function.I64Const(-static_cast<int64_t>(WasmMemoryPageSize));
          Function.I64And();
          Function.LocalSet(TargetPageLocal);
        }
        Require(Function.Br(1), "Z3-w261 inline scalar TLB hit done");
        Function.End(); // $miss

        if (IsW32) {
          Function.SetAddressMode(CodeEmitter::ModuleConfig {
              CodeEmitter::TableIndexWidth::I32,
              CodeEmitter::MemoryAddressWidth::I32});
        }
        Function.LocalGet(WasmMemFastAddrLocal);
        EmitGuestMemoryLoad(*this, IROp->Size, nullptr, 0, false);
        if (Destination) {
          Function.LocalSet(*Destination);
        } else {
          Function.Drop();
        }
        Function.End(); // $done
      };

      if (SkipL0Check) {
        if (!ReuseMruMissAddr) {
          Function.LocalSet(WasmMemFastAddrLocal);
        }
        EmitInlineMruTlbReadRefill();
        return;
      }

      Function.LocalTee(WasmMemFastAddrLocal);
      Function.LocalGet(FirstPageLocal);
      Function.I64Sub();
      Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - AccessBytes));
      Function.I64LeU();
      Function.IfLikely();
      Function.LocalGet(WasmMemFastAddrLocal);
      Function.LocalGet(FirstDeltaLocal);
      Function.I64Add();
      // Z3-w262: load directly off stack (eliminates dead local.tee WasmMemFastPtrLocal).
      EmitSpanLoadFromStack(Function, 0, IROp->Size);
      if (Destination) {
        Function.LocalSet(*Destination);
      } else {
        Function.Drop();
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
        EmitSpanLoadFromStack(Function, 0, IROp->Size);
        if (Destination) {
          Function.LocalSet(*Destination);
        } else {
          Function.Drop();
        }
        Function.Else();
      }
      if (MruMissBreakDepth.has_value()) {
        Require(Function.Br(Function.CurrentControlDepth() - *MruMissBreakDepth),
                "Wasm64 scalar MRU miss break to cold loop tail");
        if (MruMissBreakEmitted) {
          *MruMissBreakEmitted = true;
        }
        if (!DirectQuadSlot) {
          Function.End();
        }
        Function.End();
        return;
      }
      EmitInlineMruTlbReadRefill();
      if (!DirectQuadSlot) {
        Function.End();
      }
      Function.End();
      return;
    }
    EmitGuestMemoryLoad(*this, IROp->Size);
    if (Destination) {
      Function.LocalSet(*Destination);
    } else {
      Function.Drop();
    }
  } else {
    const uint32_t AccessBytes = MemoryVectorAccessBytes(IROp->Size);
    Require(!IsTSO || AccessBytes <= sizeof(uint64_t), "Wasm64 FPR TSO loads support only scalar i8/i16/i32/i64");
    auto StoreDest = [&]() {
      if (Destination) {
        Function.LocalSet(*Destination);
      } else {
        Function.Drop();
      }
    };
    if (!IsTSO && IROp->Size == IR::OpSize::i128Bit && GuestAddressSize == IR::OpSize::i64Bit) {
      if (HasHoistedStackPage) {
        const uint32_t BaseLocal = ResolveBaseLocal(Addr);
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
          Require(Function.V128Load(0, 0), "Wasm64 stack vector load128");
          StoreDest();
          Function.Else();
          Function.LocalGet(WasmMemFastAddrLocal);
          EmitGuestMemoryVectorLoad(*this, IROp->Size, 0, !HasMruPageCache);
          StoreDest();
          Function.End();
          return;
        }
      }
      if (HasMruPageCache && FastMem) {
        auto EmitFPRHostLoad = [&]() {
          Function.LocalGet(WasmMemFastPtrLocal);
          Require(Function.V128Load(0, 0), "Wasm64 MRU vector load128");
          StoreDest();
        };
        auto EmitInlineV128TlbReadRefill = [&](bool ShiftSlot2, uint32_t TargetPageLocal, uint32_t TargetDeltaLocal) {
          // Z3-w276: Inline hash-TLB read refill for Op_LoadMem FPR i128Bit (hit by real
          // libc __strchr_sse2, __strcmp_sse2, __strnlen_sse2, py_re, py_json).
          // Eliminates out-of-line ProbeReadSpan call and `hostPtr - va` undo while keeping
          // exact Read=1/epoch, 4096-16 bound, null cache, and HostDelta-first scheduling.
          constexpr uint32_t Entries = offsetof(WasmMemoryPageCache, Entries);
          constexpr uint32_t EntryGuestPage = Entries + offsetof(WasmMemoryPageCacheEntry, GuestPage);
          constexpr uint32_t EntryPerms = Entries + offsetof(WasmMemoryPageCacheEntry, Perms);
          constexpr uint32_t EntryHostDelta = Entries + offsetof(WasmMemoryPageCacheEntry, HostDelta);
          constexpr uint32_t Scale = 5;
          constexpr uint32_t Unit = 1u << Scale;
          constexpr uint32_t IndexMask = (WasmMemoryPageCacheSize - 1) * Unit;
          constexpr uint64_t EpochAndReadMask = UINT64_C(0xffffffff00000000) | WasmGuestAddressSpace::Read;
          static_assert(sizeof(WasmMemoryPageCacheEntry) == Unit);
          static_assert(WasmGuestAddressSpace::Read == 1);
          static_assert(offsetof(WasmMemoryPageCacheEntry, EntryEpoch) ==
                        offsetof(WasmMemoryPageCacheEntry, Perms) + sizeof(uint32_t));
          const bool IsW32 = SystemImports->UseMem32Table32;
          const uint32_t EntryLocal = IsW32 ? WasmMemFastPtr32Local : WasmMemFastPtrLocal;

          Require(Function.Block(), "Z3-w276 inline v128 TLB done block");
          Require(Function.Block(), "Z3-w276 inline v128 TLB miss block");
          Function.LocalGet(WasmPageCacheLocal);
          Function.I64Eqz();
          Require(Function.BrIfUnlikely(0), "Z3-w276 inline v128 TLB null cache");

          Function.LocalGet(WasmPageCacheLocal);
          Function.LocalGet(WasmMemFastAddrLocal);
          Function.I64Const(WasmMemoryPageShift - Scale);
          Function.I64ShrU();
          Function.LocalGet(WasmMemFastAddrLocal);
          Function.I64Const(WasmMemoryPageShift + WasmMemoryPageCache::MixShift - Scale);
          Function.I64ShrU();
          Function.I64Xor();
          Function.I64Const(static_cast<int64_t>(IndexMask));
          Function.I64And();
          Function.I64Add();
          if (IsW32) {
            Function.I32WrapI64();
            Function.LocalTee(EntryLocal);
            Function.SetAddressMode(CodeEmitter::ModuleConfig {
                CodeEmitter::TableIndexWidth::I32,
                CodeEmitter::MemoryAddressWidth::I64});
          } else {
            Function.LocalTee(EntryLocal);
          }
          Require(Function.I64Load(EntryPerms, 3), "Z3-w276 inline v128 TLB load perms");
          Function.I64Const(std::bit_cast<int64_t>(EpochAndReadMask));
          Function.I64And();
          Function.LocalGet(WasmMemorySeqReadTagLocal);
          Function.I64Ne();
          Require(Function.BrIfUnlikely(0), "Z3-w276 inline v128 TLB perm/epoch miss");

          Function.LocalGet(WasmMemFastAddrLocal);
          Function.LocalGet(EntryLocal);
          Require(Function.I64Load(EntryGuestPage, 3), "Z3-w276 inline v128 TLB load GuestPage");
          Function.I64Sub();
          Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - AccessBytes));
          Function.I64GtU();
          Require(Function.BrIfUnlikely(0), "Z3-w276 inline v128 TLB page/width miss");

          if (ShiftSlot2) {
            Function.LocalGet(WasmMruReadDeltaLocal);
            Function.LocalSet(WasmMruRead2DeltaLocal);
          }
          Function.LocalGet(EntryLocal);
          Require(Function.I64Load(EntryHostDelta, 3), "Z3-w276 inline v128 TLB load HostDelta");
          Function.LocalTee(TargetDeltaLocal);
          Function.LocalGet(WasmMemFastAddrLocal);
          Function.I64Add();
          if (IsW32) {
            Function.I32WrapI64();
            Require(Function.V128Load(0, 0), "Z3-w276 inline v128 TLB load128 w32");
          } else {
            Require(Function.V128Load(0, 0), "Z3-w276 inline v128 TLB load128 w64");
          }
          StoreDest();
          if (ShiftSlot2) {
            Function.LocalGet(WasmMruReadPageLocal);
            Function.LocalSet(WasmMruRead2PageLocal);
            InvalidateVerifiedSpansForDelta(WasmMruRead2DeltaLocal);
          }
          InvalidateVerifiedSpansForDelta(TargetDeltaLocal);
          Function.LocalGet(WasmMemFastAddrLocal);
          Function.I64Const(std::bit_cast<int64_t>(~WasmMemoryPageMask));
          Function.I64And();
          Function.LocalSet(TargetPageLocal);
          Require(Function.Br(1), "Z3-w276 inline v128 TLB hit done");
          Function.End(); // $miss

          if (IsW32) {
            Function.SetAddressMode(CodeEmitter::ModuleConfig {
                CodeEmitter::TableIndexWidth::I32,
                CodeEmitter::MemoryAddressWidth::I32});
          }
          Function.LocalGet(WasmMemFastAddrLocal);
          EmitGuestMemoryVectorLoad(*this, IROp->Size, 0, false);
          StoreDest();
          Function.End(); // $done
        };
        if (HasMultiPageBucketMru) {
          const uint32_t Bucket = LoweringContext::ExtractStaticPageBucket(IR, Addr, Offset);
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
          // Z3-w275: Keep computed host pointer on stack for V128Load (mirrors VectorOps H3-w284).
          Require(Function.V128Load(0, 0), "Wasm64 bucket vector load128");
          StoreDest();
          Function.Else();
          if (SystemImports != nullptr && !SystemImports->DirectFlatGuestMemory) {
            EmitInlineV128TlbReadRefill(false, BucketPageLocal, BucketDeltaLocal);
          } else {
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
            StoreDest();
            Function.Else();
            EmitSetMaskedPageFromAddr(Addr, Offset, BucketPageLocal);
            Function.LocalGet(WasmMemFastPtrLocal);
            Function.LocalGet(WasmMemFastAddrLocal);
            Function.I64Sub();
            Function.LocalSet(BucketDeltaLocal);
            InvalidateVerifiedSpansForDelta(BucketDeltaLocal);
            EmitFPRHostLoad();
            Function.End();
          }
          Function.End();
          return;
        }
        bool FallbackPreferWrite = false;
        if (!Addr.IsInvalid()) {
          const IR::PhysicalRegister Reg = Addr.IsImmediate() ? IR::PhysicalRegister(Addr) : IR::PhysicalRegister(IR.GetNode(Addr));
          FallbackPreferWrite = Reg.AsRegClass() == IR::RegClass::GPRFixed &&
                                (Reg.Reg == FEXCore::X86State::REG_RBP || Reg.Reg == FEXCore::X86State::REG_RSP);
        }
        uint32_t FirstPageLocal = 0, FirstDeltaLocal = 0, SecondPageLocal = 0, SecondDeltaLocal = 0;
        const uint32_t ReadBaseLocal = ResolveBaseLocal(Addr);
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
        // Z3-w275: Keep computed host pointer on stack for V128Load (mirrors VectorOps Z2-w296).
        Require(Function.V128Load(0, 0), "Wasm64 MRU vector load128");
        StoreDest();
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
          // Z3-w275: Keep computed host pointer on stack for V128Load (mirrors VectorOps Z2-w296).
          Require(Function.V128Load(0, 0), "Wasm64 MRU2 vector load128");
          StoreDest();
          Function.Else();
        }
        if (MruMissBreakDepth.has_value()) {
          Require(Function.Br(Function.CurrentControlDepth() - *MruMissBreakDepth),
                  "Wasm64 vector-in-LoadMem MRU miss break to cold loop tail");
          if (MruMissBreakEmitted) {
            *MruMissBreakEmitted = true;
          }
          if (!DirectQuadSlot) {
            Function.End();
          }
          Function.End();
          return;
        }
        if (SystemImports != nullptr && !SystemImports->DirectFlatGuestMemory) {
          EmitInlineV128TlbReadRefill(!DirectQuadSlot,
                                      DirectQuadSlot ? FirstPageLocal : WasmMruReadPageLocal,
                                      DirectQuadSlot ? FirstDeltaLocal : WasmMruReadDeltaLocal);
        } else {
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
          StoreDest();
          Function.Else();
          if (!DirectQuadSlot) {
            Function.LocalGet(WasmMruReadPageLocal);
            Function.LocalSet(WasmMruRead2PageLocal);
            Function.LocalGet(WasmMruReadDeltaLocal);
            Function.LocalSet(WasmMruRead2DeltaLocal);
          }
          EmitSetMaskedPageFromAddr(Addr, Offset, DirectQuadSlot ? FirstPageLocal : WasmMruReadPageLocal);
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
        }
        if (!DirectQuadSlot) {
          Function.End();
        }
        Function.End();
        return;
      }
    }
    EmitGuestMemoryVectorLoad(*this, IROp->Size);
    StoreDest();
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
    Require(Span.NextIsStore() && !Span.NextIsVector(), "Wasm64 span lost its scalar store");
    const uint32_t HostPtrLocal =
      (GuestAddressSize == IR::OpSize::i64Bit && !Span.NextUsesSecondStream()) ? WasmMemFastPtrLocal : WasmMemFastValLocal;
    const uint32_t Displacement = Span.Offsets[Span.Next++];
    auto EmitSlow = [&]() {
      EmitMemoryAddress(Function, IR, Addr, Offset, OffsetType, OffsetScale, GuestEntry);
      EmitValue(Function, IR, Value, GuestEntry);
      EmitGuestMemoryStore(*this, IROp->Size, nullptr, 0, !HasMruPageCache);
    };
    auto EmitFast = [&]() {
      // C1-w155: in w32 EmitMode::Fast, reuse pre-wrapped Stream0 hostPtr32
      // (eliminates both i32.wrap_i64 and WrapOneValueStoreAddr 3-op shuffle per store).
      const bool UsePtr32 = (HostPtrLocal == WasmMemFastPtrLocal) && Span.Stream0Ptr32Valid;
      Function.LocalGet(UsePtr32 ? WasmMemFastPtr32Local : HostPtrLocal);
      EmitValue(Function, IR, Value, GuestEntry);
      if (UsePtr32) {
        Function.SetAddressMode(CodeEmitter::ModuleConfig {
            CodeEmitter::TableIndexWidth::I32,
            CodeEmitter::MemoryAddressWidth::I64});
      }
      EmitSpanStoreOp(Function, Displacement, IROp->Size);
      if (UsePtr32) {
        Function.SetAddressMode(CodeEmitter::ModuleConfig {
            CodeEmitter::TableIndexWidth::I32,
            CodeEmitter::MemoryAddressWidth::I32});
      }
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
  if (!HasHoistedStackPage && !HasMruPageCache &&
      TryExtractFlatConstOffset(*this, Offset, OffsetType, OffsetScale, FlatDisp)) {
    EmitValue(Function, IR, Addr, GuestEntry);
    EmitValue(Function, IR, Value, GuestEntry);
    EmitGuestMemoryStore(*this, IROp->Size, nullptr, FlatDisp);
    return;
  }
  EmitMemoryAddress(Function, IR, Addr, Offset, OffsetType, OffsetScale, GuestEntry);
  if (HasHoistedStackPage && GuestAddressSize == IR::OpSize::i64Bit) {
    const uint32_t BaseLocal = ResolveBaseLocal(Addr);
    const bool IsX86Stack = (StackBaseLocal == (WasmFixedRegisterLocalBase + FEXCore::X86State::REG_RSP));
    const bool IsStackBase =
      (BaseLocal == StackBaseLocal) ||
      (IsX86Stack && BaseLocal == (WasmFixedRegisterLocalBase + FEXCore::X86State::REG_RBP));
    if (IsStackBase) {
      const uint32_t AccessBytes = ScalarSize(IROp->Size);
      Function.LocalTee(WasmMemFastAddrLocal);
      Function.LocalGet(WasmStackGuestPageLocal);
      Function.I64Sub();
      Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - AccessBytes));
      Function.I64LeU();
      Function.IfLikely();
      Function.LocalGet(WasmMemFastAddrLocal);
      Function.LocalGet(WasmStackHostDeltaLocal);
      Function.I64Add();
      EmitValue(Function, IR, Value, GuestEntry);
      EmitSpanStoreOp(Function, 0, IROp->Size);
      Function.Else();
      if (MruMissBreakDepth.has_value()) {
        Require(Function.Br(Function.CurrentControlDepth() - *MruMissBreakDepth),
                "Wasm64 stack store MRU miss break to cold loop tail");
        if (MruMissBreakEmitted) {
          *MruMissBreakEmitted = true;
        }
        Function.End();
        return;
      }
      Function.LocalGet(WasmMemFastAddrLocal);
      EmitValue(Function, IR, Value, GuestEntry);
      EmitGuestMemoryStore(*this, IROp->Size, nullptr, 0, !HasMruPageCache);
      Function.End();
      return;
    }
  }
  if (HasMruPageCache && FastMem && GuestAddressSize == IR::OpSize::i64Bit) {
    const uint32_t AccessBytes = ScalarSize(IROp->Size);
    const auto [WritePageLocal, WriteDeltaLocal] = GetWriteMruLocals(ResolveBaseLocal(Addr));
    Function.LocalTee(WasmMemFastAddrLocal);
    Function.LocalGet(WritePageLocal);
    Function.I64Sub();
    Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - AccessBytes));
    Function.I64LeU();
    Function.IfLikely();
    Function.LocalGet(WasmMemFastAddrLocal);
    Function.LocalGet(WriteDeltaLocal);
    Function.I64Add();
    EmitValue(Function, IR, Value, GuestEntry);
    EmitSpanStoreOp(Function, 0, IROp->Size);
    Function.Else();
    if (MruMissBreakDepth.has_value()) {
      Require(Function.Br(Function.CurrentControlDepth() - *MruMissBreakDepth),
              "Wasm64 scalar store MRU miss break to cold loop tail");
      if (MruMissBreakEmitted) {
        *MruMissBreakEmitted = true;
      }
      Function.End();
      return;
    }
    // Z3-w271: Inline pure-store hash-TLB write refill for scalar StoreCount==1 / Load+Store
    // loops. Checks Write-only permission `(Perms & 2) == 2` and live `EntryEpoch` (matching
    // ExternalGuestMemory's `NeedPerm=2` pure-store cache entries and WafexMemoryStore without
    // weakening ProbeWriteSpan, which stays strict RW=3 for RMW/atomics). Keeps the 12-op/1-wrap
    // w32 hash, register-only `va & -4096`, and direct HostDelta load (no undo).
    if (SystemImports != nullptr && !SystemImports->DirectFlatGuestMemory) {
      constexpr uint32_t Entries = offsetof(WasmMemoryPageCache, Entries);
      constexpr uint32_t EntryGuestPage = Entries + offsetof(WasmMemoryPageCacheEntry, GuestPage);
      constexpr uint32_t EntryPerms = Entries + offsetof(WasmMemoryPageCacheEntry, Perms);
      constexpr uint32_t EntryHostDelta = Entries + offsetof(WasmMemoryPageCacheEntry, HostDelta);
      constexpr uint32_t Scale = 5;
      constexpr uint32_t Unit = 1u << Scale;
      constexpr uint32_t IndexMask = (WasmMemoryPageCacheSize - 1) * Unit;
      constexpr uint64_t EpochAndWriteMask = UINT64_C(0xffffffff00000000) | WasmGuestAddressSpace::Write;
      static_assert(sizeof(WasmMemoryPageCacheEntry) == Unit);
      static_assert(WasmGuestAddressSpace::Read == 1 && WasmGuestAddressSpace::Write == 2);
      static_assert(offsetof(WasmMemoryPageCacheEntry, EntryEpoch) ==
                    offsetof(WasmMemoryPageCacheEntry, Perms) + sizeof(uint32_t));
      const bool IsW32 = SystemImports->UseMem32Table32;
      const bool HasCachedPageMask =
        CachedPageBaseValid && CachedPageMaskScratch != UINT32_MAX &&
        Offset.IsInvalid() && !Addr.IsInvalid() && !Addr.IsImmediate() &&
        IR::PhysicalRegister(IR.GetNode(Addr)).Raw == CachedPageBaseRaw;

      Require(Function.Block(), "Z3-w271 inline scalar store TLB done block");
      Require(Function.Block(), "Z3-w271 inline scalar store TLB miss block");

      Function.LocalGet(WasmPageCacheLocal);
      Function.I64Eqz();
      Require(Function.BrIfUnlikely(0), "Z3-w271 inline scalar store TLB null cache");

      Function.LocalGet(WasmPageCacheLocal);
      Function.LocalGet(WasmMemFastAddrLocal);
      Function.I64Const(WasmMemoryPageShift - Scale);
      Function.I64ShrU();
      Function.LocalGet(WasmMemFastAddrLocal);
      Function.I64Const(WasmMemoryPageShift + WasmMemoryPageCache::MixShift - Scale);
      Function.I64ShrU();
      Function.I64Xor();
      Function.I64Const(static_cast<int64_t>(IndexMask));
      Function.I64And();
      Function.I64Add();
      if (IsW32) {
        Function.I32WrapI64();
        Function.LocalTee(WasmMemFastPtr32Local);
        Function.SetAddressMode(CodeEmitter::ModuleConfig {
            CodeEmitter::TableIndexWidth::I32,
            CodeEmitter::MemoryAddressWidth::I64});
      } else {
        Function.LocalTee(WasmMemFastPtrLocal);
      }

      // Single 64-bit load checks EntryEpoch and pure-store Write permission bit (bit 1).
      Require(Function.I64Load(EntryPerms, 3), "Z3-w271 inline scalar store TLB load perms");
      Function.I64Const(std::bit_cast<int64_t>(EpochAndWriteMask));
      Function.I64And();
      Function.LocalGet(WasmMemorySeqReadTagLocal);
      Function.I64Const(static_cast<int64_t>(WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write));
      Function.I64Xor(); // (Epoch<<32 | 1) ^ 3 == (Epoch<<32 | 2)
      Function.I64Ne();
      Require(Function.BrIfUnlikely(0), "Z3-w271 inline scalar store TLB perm/epoch miss");

      // Unsigned subtract rejects va < GuestPage (incl. va < 4096) and cross-page stores.
      Function.LocalGet(WasmMemFastAddrLocal);
      Function.LocalGet(IsW32 ? WasmMemFastPtr32Local : WasmMemFastPtrLocal);
      Require(Function.I64Load(EntryGuestPage, 3), "Z3-w271 inline scalar store TLB load GuestPage");
      Function.I64Sub();
      Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - AccessBytes));
      Function.I64GtU();
      Require(Function.BrIfUnlikely(0), "Z3-w271 inline scalar store TLB page/width miss");

      // Z3-w274: Issue HostDelta load + guest store before updating WritePageLocal.
      Function.LocalGet(IsW32 ? WasmMemFastPtr32Local : WasmMemFastPtrLocal);
      Require(Function.I64Load(EntryHostDelta, 3), "Z3-w271 inline scalar store TLB load HostDelta");
      Function.LocalTee(WriteDeltaLocal);
      Function.LocalGet(WasmMemFastAddrLocal);
      Function.I64Add();
      if (IsW32) {
        Function.I32WrapI64();
        EmitValue(Function, IR, Value, GuestEntry);
        EmitSpanStoreOp(Function, 0, IROp->Size);
        Function.SetAddressMode(CodeEmitter::ModuleConfig {
            CodeEmitter::TableIndexWidth::I32,
            CodeEmitter::MemoryAddressWidth::I32});
      } else {
        EmitValue(Function, IR, Value, GuestEntry);
        EmitSpanStoreOp(Function, 0, IROp->Size);
      }
      if (HasCachedPageMask) {
        Function.LocalGet(CachedPageMaskScratch);
        Function.LocalSet(WritePageLocal);
      } else {
        Function.LocalGet(WasmMemFastAddrLocal);
        Function.I64Const(-static_cast<int64_t>(WasmMemoryPageSize));
        Function.I64And();
        Function.LocalSet(WritePageLocal);
      }
      // Z3-w295: Updating WriteDeltaLocal with a W-only (Perms=2) refill can
      // alias an earlier RW VerifiedSpan/VerifiedSpan2 entry in the same BB.
      if (VerifiedSpanValid && VerifiedSpanDeltaLocal == WriteDeltaLocal) {
        VerifiedSpanValid = false;
        VerifiedSpanBaseRaw = 0;
        VerifiedSpanDeltaLocal = UINT32_MAX;
      }
      if (VerifiedSpan2Valid && VerifiedSpan2DeltaLocal == WriteDeltaLocal) {
        VerifiedSpan2Valid = false;
        VerifiedSpan2BaseRaw = 0;
        VerifiedSpan2DeltaLocal = UINT32_MAX;
      }
      Require(Function.Br(1), "Z3-w271 inline scalar store TLB hit done");
      Function.End(); // $miss

      if (IsW32) {
        Function.SetAddressMode(CodeEmitter::ModuleConfig {
            CodeEmitter::TableIndexWidth::I32,
            CodeEmitter::MemoryAddressWidth::I32});
      }
      Function.LocalGet(WasmMemFastAddrLocal);
      EmitValue(Function, IR, Value, GuestEntry);
      EmitGuestMemoryStore(*this, IROp->Size, nullptr, 0, false);
      Function.End(); // $done
      Function.End(); // MRU else
      return;
    }
    Function.LocalGet(WasmMemFastAddrLocal);
    Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - AccessBytes));
    Function.LocalGet(WasmPageCacheLocal);
    Function.LocalGet(WasmMemorySeqReadTagLocal);
    FastMem->EmitCall(Function, WasmFastMemKind::ProbeWriteSpan, 0);
    Function.LocalTee(WasmMemFastPtrLocal);
    Function.I64Eqz();
    Function.IfUnlikely();
    Function.LocalGet(WasmMemFastAddrLocal);
    EmitValue(Function, IR, Value, GuestEntry);
    EmitGuestMemoryStore(*this, IROp->Size, nullptr, 0, false);
    Function.Else();
    EmitSetMaskedPageFromAddr(Addr, Offset, WritePageLocal);
    Function.LocalGet(WasmMemFastPtrLocal);
    Function.LocalGet(WasmMemFastAddrLocal);
    Function.I64Sub();
    Function.LocalSet(WriteDeltaLocal);
    // Z3-w295: Invalidate any VerifiedSpan/VerifiedSpan2 backed by WriteDeltaLocal.
    if (VerifiedSpanValid && VerifiedSpanDeltaLocal == WriteDeltaLocal) {
      VerifiedSpanValid = false;
      VerifiedSpanBaseRaw = 0;
      VerifiedSpanDeltaLocal = UINT32_MAX;
    }
    if (VerifiedSpan2Valid && VerifiedSpan2DeltaLocal == WriteDeltaLocal) {
      VerifiedSpan2Valid = false;
      VerifiedSpan2BaseRaw = 0;
      VerifiedSpan2DeltaLocal = UINT32_MAX;
    }
    Function.LocalGet(WasmMemFastPtrLocal);
    EmitValue(Function, IR, Value, GuestEntry);
    EmitSpanStoreOp(Function, 0, IROp->Size);
    Function.End();
    Function.End();
    return;
  }
  EmitValue(Function, IR, Value, GuestEntry);
  EmitGuestMemoryStore(*this, IROp->Size);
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

  bool TryEmitBatchedStackPops(LoweringContext& Context, IR::Ref FirstNode) {
    if (!Context.HasHoistedStackPage || Context.GuestAddressSize != IR::OpSize::i64Bit) {
      return false;
    }
    const auto& IR = Context.IR;
    constexpr uint32_t RSPLocal = WasmFixedRegisterLocalBase + FEXCore::X86State::REG_RSP;
    std::array<uint32_t, 8> Dests {};
    std::array<uint64_t, 8> OpRIPs {};
    uint32_t TotalQwords = 0;
    uint32_t OpCount = 0;
    uint64_t ScanRIP = Context.CurrentGuestRIP;

    auto TryAppendPop = [&](IR::Ref Node, const IR::IROp_Header* Op) -> bool {
      if (Op->Op == IR::IROps::OP_POP) {
        const auto* Pop = IR.GetOp<IR::IROp_Pop>(Node);
        if (Op->Size != IR::OpSize::i64Bit || ScalarSize(Pop->Size) != 8 || TotalQwords + 1 > 8) {
          return false;
        }
        const uint32_t AddrLocal = StackOutputLocal(IR, Pop->InoutAddr, "batched pop address");
        const uint32_t ValLocal = StackOutputLocal(IR, Pop->OutValue, "batched pop value");
        if (AddrLocal != RSPLocal || ValLocal == RSPLocal) {
          return false;
        }
        Dests[TotalQwords] = ValLocal;
        OpRIPs[TotalQwords] = ScanRIP;
        ++TotalQwords;
        ++OpCount;
        return true;
      }
      if (Op->Op == IR::IROps::OP_POPTWO) {
        const auto* Pop = IR.GetOp<IR::IROp_PopTwo>(Node);
        if (Op->Size != IR::OpSize::i64Bit || ScalarSize(Pop->Size) != 8 || TotalQwords + 2 > 8) {
          return false;
        }
        const uint32_t AddrLocal = StackOutputLocal(IR, Pop->InoutAddr, "batched pop-two address");
        const uint32_t Val1Local = StackOutputLocal(IR, Pop->OutValue1, "batched pop-two first value");
        const uint32_t Val2Local = StackOutputLocal(IR, Pop->OutValue2, "batched pop-two second value");
        if (AddrLocal != RSPLocal || Val1Local == RSPLocal || Val2Local == RSPLocal) {
          return false;
        }
        Dests[TotalQwords] = Val1Local;
        OpRIPs[TotalQwords] = ScanRIP;
        Dests[TotalQwords + 1] = Val2Local;
        OpRIPs[TotalQwords + 1] = ScanRIP;
        TotalQwords += 2;
        ++OpCount;
        return true;
      }
      return false;
    };

    auto It = IR.at(FirstNode);
    const auto [FirstRef, FirstOp] = *It;
    if (!TryAppendPop(FirstRef, FirstOp)) {
      return false;
    }
    ++It;
    while (It != IR.end() && TotalQwords < 8) {
      const auto [Node, Op] = *It;
      if (Op->Op == IR::IROps::OP_GUESTOPCODE) {
        const auto* Marker = IR.GetOp<IR::IROp_GuestOpcode>(Node);
        ScanRIP = ResolveSignedGuestOffset(Context.GuestEntry, static_cast<uint32_t>(Marker->GuestEntryOffset));
        ++It;
        continue;
      }
      if (Op->Op == IR::IROps::OP_INVALIDATEFLAGS) {
        ++It;
        continue;
      }
      if (!TryAppendPop(Node, Op)) {
        break;
      }
      ++It;
    }

    if (OpCount < 2) {
      return false;
    }

    Context.SkipStackPopOps = OpCount - 1;
    auto& Function = Context.Function;
    const uint32_t TotalBytes = TotalQwords * 8u;
    Function.LocalGet(RSPLocal);
    Function.LocalTee(WasmScratchLocal0);
    Function.LocalGet(WasmStackGuestPageLocal);
    Function.I64Sub();
    Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - TotalBytes));
    Function.I64LeU();
    Function.IfLikely();
    Function.LocalGet(WasmScratchLocal0);
    Function.LocalGet(WasmStackHostDeltaLocal);
    Function.I64Add();
    Function.LocalSet(WasmMemFastPtrLocal);
    for (uint32_t i = 0; i < TotalQwords; ++i) {
      Function.LocalGet(WasmMemFastPtrLocal);
      Require(Function.I64Load(i * 8u, 0), "Wasm64 batched stack pop load");
      Function.LocalSet(Dests[i]);
    }
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(static_cast<int64_t>(TotalBytes));
    Function.I64Add();
    Function.LocalSet(RSPLocal);
    Function.Else();
    const uint64_t SavedGuestRIP = Context.CurrentGuestRIP;
    uint64_t LastEmittedRIP = Context.CurrentGuestRIP;
    for (uint32_t i = 0; i < TotalQwords; ++i) {
      if (OpRIPs[i] != LastEmittedRIP) {
        Function.I64ConstPcRel(OpRIPs[i], Context.GuestEntry);
        Function.LocalSet(WasmActiveGuestRIPLocal);
        Context.CurrentGuestRIP = OpRIPs[i];
        LastEmittedRIP = OpRIPs[i];
      }
      Function.LocalGet(RSPLocal);
      EmitGuestMemoryLoad(Context, IR::OpSize::i64Bit);
      Function.LocalSet(WasmScratchLocal1);
      Function.LocalGet(RSPLocal);
      Function.I64Const(8);
      Function.I64Add();
      Function.LocalSet(RSPLocal);
      Function.LocalGet(WasmScratchLocal1);
      Function.LocalSet(Dests[i]);
    }
    Context.CurrentGuestRIP = SavedGuestRIP;
    Function.End();
    return true;
  }

  bool TryEmitBatchedStackPushes(LoweringContext& Context, IR::Ref FirstNode) {
    if (!Context.HasHoistedStackPage || Context.GuestAddressSize != IR::OpSize::i64Bit) {
      return false;
    }
    const auto& IR = Context.IR;
    constexpr uint32_t RSPLocal = WasmFixedRegisterLocalBase + FEXCore::X86State::REG_RSP;
    std::array<IR::OrderedNodeWrapper, 8> Values;
    std::array<uint64_t, 8> OpRIPs {};
    uint32_t TotalQwords = 0;
    uint32_t PushOpCount = 0;
    uint64_t ScanRIP = Context.CurrentGuestRIP;
    std::optional<uint32_t> FramePtrLocal;
    uint32_t FramePtrAfterQwords = 0;
    std::optional<uint32_t> PendingFramePtrLocal;
    uint32_t PendingFramePtrAfterQwords = 0;
    IR::Ref LastConsumedNode = nullptr;

    auto IsSafePushValue = [&](IR::OrderedNodeWrapper Val) -> bool {
      if (Val.IsInvalid()) {
        return false;
      }
      if (!Val.IsImmediate()) {
        const auto Op = IR.GetOp<IR::IROp_Header>(Val)->Op;
        if (Op == IR::IROps::OP_INLINECONSTANT || Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
          return true;
        }
      }
      const IR::PhysicalRegister Reg = Val.IsImmediate() ? IR::PhysicalRegister(Val) : IR::PhysicalRegister(IR.GetNode(Val));
      if (Reg.IsInvalid() || (Reg.AsRegClass() != IR::RegClass::GPR && Reg.AsRegClass() != IR::RegClass::GPRFixed)) {
        return false;
      }
      const uint32_t ValLocal = LocalForRegister(Reg);
      if (ValLocal == RSPLocal) {
        return false;
      }
      if (FramePtrLocal && ValLocal == *FramePtrLocal) {
        return false;
      }
      if (PendingFramePtrLocal && ValLocal == *PendingFramePtrLocal) {
        return false;
      }
      return true;
    };

    auto TryAppendPush = [&](IR::Ref Node, const IR::IROp_Header* Op) -> bool {
      if (Op->Op == IR::IROps::OP_PUSH) {
        const auto* Push = IR.GetOp<IR::IROp_Push>(Node);
        if (Op->Size != IR::OpSize::i64Bit || ScalarSize(Push->ValueSize) != 8 || TotalQwords + 1 > 8) {
          return false;
        }
        const uint32_t AddrLocal = StackOutputLocal(IR, Push->Addr, "batched push address");
        const IR::PhysicalRegister Dest(Node);
        if (Dest.IsInvalid() || LocalForRegister(Dest) != RSPLocal || AddrLocal != RSPLocal || !IsSafePushValue(Push->Value)) {
          return false;
        }
        if (PendingFramePtrLocal && !FramePtrLocal) {
          FramePtrLocal = PendingFramePtrLocal;
          FramePtrAfterQwords = PendingFramePtrAfterQwords;
          PendingFramePtrLocal.reset();
        }
        Values[TotalQwords] = Push->Value;
        OpRIPs[TotalQwords] = ScanRIP;
        ++TotalQwords;
        ++PushOpCount;
        LastConsumedNode = Node;
        return true;
      }
      if (Op->Op == IR::IROps::OP_PUSHTWO) {
        const auto* Push = IR.GetOp<IR::IROp_PushTwo>(Node);
        if (ScalarSize(Push->ValueSize) != 8 || TotalQwords + 2 > 8) {
          return false;
        }
        const uint32_t AddrLocal = StackOutputLocal(IR, Push->Addr, "batched push-two address");
        if (AddrLocal != RSPLocal || !IsSafePushValue(Push->Value2) || !IsSafePushValue(Push->Value1)) {
          return false;
        }
        if (PendingFramePtrLocal && !FramePtrLocal) {
          FramePtrLocal = PendingFramePtrLocal;
          FramePtrAfterQwords = PendingFramePtrAfterQwords;
          PendingFramePtrLocal.reset();
        }
        Values[TotalQwords] = Push->Value2;
        OpRIPs[TotalQwords] = ScanRIP;
        Values[TotalQwords + 1] = Push->Value1;
        OpRIPs[TotalQwords + 1] = ScanRIP;
        TotalQwords += 2;
        ++PushOpCount;
        LastConsumedNode = Node;
        return true;
      }
      if ((Op->Op == IR::IROps::OP_STOREREGISTER || Op->Op == IR::IROps::OP_COPY) &&
          !FramePtrLocal && !PendingFramePtrLocal && TotalQwords >= 1 && Op->Size == IR::OpSize::i64Bit) {
        const IR::OrderedNodeWrapper Src =
          Op->Op == IR::IROps::OP_STOREREGISTER ? IR.GetOp<IR::IROp_StoreRegister>(Node)->Value
                                                : IR.GetOp<IR::IROp_Copy>(Node)->Source;
        if (Src.IsInvalid() || !Src.IsImmediate()) {
          if (Src.IsInvalid()) {
            return false;
          }
          const auto SrcOp = IR.GetOp<IR::IROp_Header>(Src)->Op;
          if (SrcOp == IR::IROps::OP_INLINECONSTANT || SrcOp == IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
            return false;
          }
        }
        const IR::PhysicalRegister SrcReg = Src.IsImmediate() ? IR::PhysicalRegister(Src) : IR::PhysicalRegister(IR.GetNode(Src));
        const IR::PhysicalRegister DestReg(Node);
        if (SrcReg.IsInvalid() || DestReg.IsInvalid() ||
            (SrcReg.AsRegClass() != IR::RegClass::GPR && SrcReg.AsRegClass() != IR::RegClass::GPRFixed) ||
            (DestReg.AsRegClass() != IR::RegClass::GPR && DestReg.AsRegClass() != IR::RegClass::GPRFixed)) {
          return false;
        }
        const uint32_t SrcLocal = LocalForRegister(SrcReg);
        const uint32_t DestLocal = LocalForRegister(DestReg);
        if (SrcLocal != RSPLocal || DestLocal == RSPLocal) {
          return false;
        }
        PendingFramePtrLocal = DestLocal;
        PendingFramePtrAfterQwords = TotalQwords;
        return true;
      }
      return false;
    };

    auto It = IR.at(FirstNode);
    const auto [FirstRef, FirstOp] = *It;
    if (!TryAppendPush(FirstRef, FirstOp)) {
      return false;
    }
    ++It;
    while (It != IR.end() && TotalQwords < 8) {
      const auto [Node, Op] = *It;
      if (Op->Op == IR::IROps::OP_GUESTOPCODE) {
        const auto* Marker = IR.GetOp<IR::IROp_GuestOpcode>(Node);
        ScanRIP = ResolveSignedGuestOffset(Context.GuestEntry, static_cast<uint32_t>(Marker->GuestEntryOffset));
        ++It;
        continue;
      }
      if (Op->Op == IR::IROps::OP_INVALIDATEFLAGS) {
        ++It;
        continue;
      }
      if (!TryAppendPush(Node, Op)) {
        break;
      }
      ++It;
    }

    if (PushOpCount < 2 || TotalQwords < 2 || LastConsumedNode == nullptr || LastConsumedNode == FirstNode) {
      return false;
    }

    Context.SkipStackPushUntil = LastConsumedNode;
    auto& Function = Context.Function;
    const uint32_t TotalBytes = TotalQwords * 8u;
    Function.LocalGet(RSPLocal);
    Function.I64Const(static_cast<int64_t>(TotalBytes));
    Function.I64Sub();
    Function.LocalTee(WasmScratchLocal2);
    Function.LocalGet(WasmStackGuestPageLocal);
    Function.I64Sub();
    Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - TotalBytes));
    Function.I64LeU();
    Function.IfLikely();
    Function.LocalGet(WasmScratchLocal2);
    Function.LocalGet(WasmStackHostDeltaLocal);
    Function.I64Add();
    Function.LocalSet(WasmMemFastPtrLocal);
    for (uint32_t i = 0; i < TotalQwords; ++i) {
      Function.LocalGet(WasmMemFastPtrLocal);
      EmitValue(Function, IR, Values[i], Context.GuestEntry);
      Require(Function.I64Store((TotalQwords - 1u - i) * 8u, 0), "Wasm64 batched stack push store");
    }
    if (FramePtrLocal.has_value()) {
      Function.LocalGet(WasmScratchLocal2);
      const uint32_t FrameOff = (TotalQwords - FramePtrAfterQwords) * 8u;
      if (FrameOff != 0) {
        Function.I64Const(static_cast<int64_t>(FrameOff));
        Function.I64Add();
      }
      Function.LocalSet(*FramePtrLocal);
    }
    Function.LocalGet(WasmScratchLocal2);
    Function.LocalSet(RSPLocal);
    Function.Else();
    const uint64_t SavedGuestRIP = Context.CurrentGuestRIP;
    uint64_t LastEmittedRIP = Context.CurrentGuestRIP;
    for (uint32_t i = 0; i < TotalQwords; ++i) {
      if (OpRIPs[i] != LastEmittedRIP) {
        Function.I64ConstPcRel(OpRIPs[i], Context.GuestEntry);
        Function.LocalSet(WasmActiveGuestRIPLocal);
        Context.CurrentGuestRIP = OpRIPs[i];
        LastEmittedRIP = OpRIPs[i];
      }
      EmitValue(Function, IR, Values[i], Context.GuestEntry);
      Function.LocalSet(WasmScratchLocal0);
      Function.LocalGet(RSPLocal);
      Function.I64Const(8);
      Function.I64Sub();
      Function.LocalTee(WasmScratchLocal2);
      Function.LocalGet(WasmScratchLocal0);
      EmitGuestMemoryStore(Context, IR::OpSize::i64Bit);
      Function.LocalGet(WasmScratchLocal2);
      Function.LocalSet(RSPLocal);
      if (FramePtrLocal.has_value() && i + 1 == FramePtrAfterQwords) {
        Function.LocalGet(RSPLocal);
        Function.LocalSet(*FramePtrLocal);
      }
    }
    Context.CurrentGuestRIP = SavedGuestRIP;
    Function.End();
    return true;
  }
} // namespace

void LoweringContext::Op_Stack(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_PUSH: {
    if (TryEmitBatchedStackPushes(*this, CodeNode)) {
      return;
    }
    const auto* Push = IR.GetOp<IR::IROp_Push>(CodeNode);
    const uint32_t ValueBytes = ScalarSize(Push->ValueSize);
    (void)RequireIntegerBitWidth(IROp->Size); // Push HeaderSize carries the address mode width.

    // Value may alias Addr (for example PUSH RSP), and the result aliases Addr.
    // Save both before adjusting the pointer or writing the result register.
    EmitValue(Function, IR, Push->Value, GuestEntry);
    Function.LocalSet(WasmScratchLocal0);
    EmitValue(Function, IR, Push->Addr, GuestEntry);
    Function.I64Const(ValueBytes);
    Function.I64Sub();
    NormalizeIntegerTop(Function, IROp->Size);
    Function.LocalTee(WasmScratchLocal2);

    if (HasHoistedStackPage && GuestAddressSize == IR::OpSize::i64Bit && ValueBytes == 8) {
      Function.LocalGet(WasmStackGuestPageLocal);
      Function.I64Sub();
      Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - 8));
      Function.I64LeU();
      Function.IfLikely();
      Function.LocalGet(WasmScratchLocal2);
      Function.LocalGet(WasmStackHostDeltaLocal);
      Function.I64Add();
      Function.LocalGet(WasmScratchLocal0);
      Require(Function.I64Store(0, 0), "Wasm64 stack-page push store");
      Function.Else();
      Function.LocalGet(WasmScratchLocal2);
      Function.LocalGet(WasmScratchLocal0);
      EmitGuestMemoryStore(*this, Push->ValueSize, nullptr, 0, !HasMruPageCache);
      Function.End();
    } else {
      Function.LocalGet(WasmScratchLocal0);
      EmitGuestMemoryStore(*this, Push->ValueSize, nullptr, 0, !HasMruPageCache);
    }

    Function.LocalGet(WasmScratchLocal2);
    const IR::PhysicalRegister Destination(CodeNode);
    Require(!Destination.IsInvalid(), "Wasm64 push has an invalid destination register");
    Function.LocalSet(LocalForRegister(Destination));
    return;
  }
  case IR::IROps::OP_PUSHTWO: {
    if (TryEmitBatchedStackPushes(*this, CodeNode)) {
      return;
    }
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
    Function.I64Const(2 * ValueBytes);
    Function.I64Sub();
    NormalizeIntegerTop(Function, AddrSize);
    Function.LocalTee(WasmArithmeticResultLocal);

    // The earlier push writes first at the higher address; the later push is
    // then stored at the final stack pointer.
    if (GuestAddressSize == IR::OpSize::i64Bit && FastMem && HasHoistedPageCache && (ValueBytes == 4 || ValueBytes == 8)) {
      if (HasHoistedStackPage) {
        Function.LocalGet(WasmStackGuestPageLocal);
        Function.I64Sub();
        Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - 2 * ValueBytes));
        Function.I64LeU();
        Function.IfLikely();
        Function.LocalGet(WasmArithmeticResultLocal);
        Function.LocalGet(WasmStackHostDeltaLocal);
        Function.I64Add();
        Function.LocalTee(WasmMemFastPtrLocal);
        Function.LocalGet(WasmScratchLocal1);
        EmitSpanStoreOp(Function, ValueBytes, Push->ValueSize);

        Function.LocalGet(WasmMemFastPtrLocal);
        Function.LocalGet(WasmScratchLocal0);
        EmitSpanStoreOp(Function, 0, Push->ValueSize);
        Function.Else();
        EmitInlinePureStoreSpanProbe(Function, WasmArithmeticResultLocal, WasmMemoryPageSize - 2 * ValueBytes,
                                     WasmMemFastPtrLocal, WasmPageCacheLocal, WasmMemorySeqReadTagLocal);
        Function.LocalGet(WasmMemFastPtrLocal);
        Function.I64Eqz();
        Function.IfUnlikely();
        Function.LocalGet(WasmArithmeticResultLocal);
        Function.I64Const(ValueBytes);
        Function.I64Add();
        Function.LocalGet(WasmScratchLocal1);
        EmitGuestMemoryStore(*this, Push->ValueSize, nullptr, 0, !HasMruPageCache);

        Function.LocalGet(WasmArithmeticResultLocal);
        Function.LocalGet(WasmScratchLocal0);
        EmitGuestMemoryStore(*this, Push->ValueSize, nullptr, 0, !HasMruPageCache);
        Function.Else();
        Function.LocalGet(WasmMemFastPtrLocal);
        Function.LocalGet(WasmScratchLocal1);
        EmitSpanStoreOp(Function, ValueBytes, Push->ValueSize);

        Function.LocalGet(WasmMemFastPtrLocal);
        Function.LocalGet(WasmScratchLocal0);
        EmitSpanStoreOp(Function, 0, Push->ValueSize);
        Function.End();
        Function.End();
      } else {
        Function.Drop(); // WasmArithmeticResultLocal was left on stack by LocalTee above
        EmitInlinePureStoreSpanProbe(Function, WasmArithmeticResultLocal, WasmMemoryPageSize - 2 * ValueBytes,
                                     WasmMemFastPtrLocal, WasmPageCacheLocal, WasmMemorySeqReadTagLocal);
        Function.LocalGet(WasmMemFastPtrLocal);
        Function.I64Eqz();
        Function.IfUnlikely();
        Function.LocalGet(WasmArithmeticResultLocal);
        Function.I64Const(ValueBytes);
        Function.I64Add();
        Function.LocalGet(WasmScratchLocal1);
        EmitGuestMemoryStore(*this, Push->ValueSize, nullptr, 0, !HasMruPageCache);

        Function.LocalGet(WasmArithmeticResultLocal);
        Function.LocalGet(WasmScratchLocal0);
        EmitGuestMemoryStore(*this, Push->ValueSize, nullptr, 0, !HasMruPageCache);
        Function.Else();
        Function.LocalGet(WasmMemFastPtrLocal);
        Function.LocalGet(WasmScratchLocal1);
        EmitSpanStoreOp(Function, ValueBytes, Push->ValueSize);

        Function.LocalGet(WasmMemFastPtrLocal);
        Function.LocalGet(WasmScratchLocal0);
        EmitSpanStoreOp(Function, 0, Push->ValueSize);
        Function.End();
      }
    } else {
      Function.I64Const(ValueBytes);
      Function.I64Add();
      NormalizeIntegerTop(Function, AddrSize);
      Function.LocalGet(WasmScratchLocal1);
      EmitGuestMemoryStore(*this, Push->ValueSize, nullptr, 0, !HasMruPageCache);

      Function.LocalGet(WasmArithmeticResultLocal);
      Function.LocalGet(WasmScratchLocal0);
      EmitGuestMemoryStore(*this, Push->ValueSize, nullptr, 0, !HasMruPageCache);
    }

    Function.LocalGet(WasmArithmeticResultLocal);
    Function.LocalSet(StackOutputLocal(IR, Push->Addr, "push-two address"));
    return;
  }
  case IR::IROps::OP_POP: {
    if (SkipStackPopOps > 0) {
      --SkipStackPopOps;
      return;
    }
    if (TryEmitBatchedStackPops(*this, CodeNode)) {
      return;
    }
    const auto* Pop = IR.GetOp<IR::IROp_Pop>(CodeNode);
    const uint32_t ValueBytes = ScalarSize(Pop->Size);
    const IR::OpSize AddrSize = IROp->Size == IR::OpSize::i16Bit ? GuestAddressSize : IROp->Size;
    (void)RequireIntegerBitWidth(AddrSize);
    const uint32_t AddressLocal = StackOutputLocal(IR, Pop->InoutAddr, "pop address");
    const uint32_t ValueLocal = StackOutputLocal(IR, Pop->OutValue, "pop value");

    EmitValue(Function, IR, Pop->InoutAddr, GuestEntry);
    NormalizeIntegerTop(Function, AddrSize);
    Function.LocalTee(WasmScratchLocal0);

    if (HasHoistedStackPage && GuestAddressSize == IR::OpSize::i64Bit && ValueBytes == 8) {
      Function.LocalGet(WasmStackGuestPageLocal);
      Function.I64Sub();
      Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - 8));
      Function.I64LeU();
      Function.IfLikely();
      Function.LocalGet(WasmScratchLocal0);
      Function.LocalGet(WasmStackHostDeltaLocal);
      Function.I64Add();
      Require(Function.I64Load(0, 0), "Wasm64 stack-page pop load");
      Function.LocalSet(WasmScratchLocal1);
      Function.Else();
      Function.LocalGet(WasmScratchLocal0);
      EmitGuestMemoryLoad(*this, Pop->Size, nullptr, 0, !HasMruPageCache);
      Function.LocalSet(WasmScratchLocal1);
      Function.End();
    } else {
      EmitGuestMemoryLoad(*this, Pop->Size, nullptr, 0, !HasMruPageCache);
      Function.LocalSet(WasmScratchLocal1);
    }

    // Update AddressLocal before ValueLocal so `pop rsp` (ValueLocal == AddressLocal)
    // leaves the popped value in RSP, matching x86 architectural semantics.
    Function.LocalGet(WasmScratchLocal0);
    EmitStackPointerAdd(Function, ValueBytes);
    NormalizeIntegerTop(Function, AddrSize);
    Function.LocalSet(AddressLocal);
    Function.LocalGet(WasmScratchLocal1);
    Function.LocalSet(ValueLocal);
    return;
  }
  case IR::IROps::OP_POPTWO: {
    if (SkipStackPopOps > 0) {
      --SkipStackPopOps;
      return;
    }
    if (TryEmitBatchedStackPops(*this, CodeNode)) {
      return;
    }
    const auto* Pop = IR.GetOp<IR::IROp_PopTwo>(CodeNode);
    const uint32_t ValueBytes = ScalarSize(Pop->Size);
    (void)RequireIntegerBitWidth(IROp->Size);
    const uint32_t AddressLocal = StackOutputLocal(IR, Pop->InoutAddr, "pop-two address");
    const uint32_t Value1Local = StackOutputLocal(IR, Pop->OutValue1, "pop-two first value");
    const uint32_t Value2Local = StackOutputLocal(IR, Pop->OutValue2, "pop-two second value");

    EmitValue(Function, IR, Pop->InoutAddr, GuestEntry);
    NormalizeIntegerTop(Function, IROp->Size);
    Function.LocalTee(WasmScratchLocal0);

    if (Value1Local != AddressLocal && GuestAddressSize == IR::OpSize::i64Bit &&
        FastMem && HasHoistedPageCache && (ValueBytes == 4 || ValueBytes == 8)) {
      if (HasHoistedStackPage) {
        Function.LocalGet(WasmStackGuestPageLocal);
        Function.I64Sub();
        Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - 2 * ValueBytes));
        Function.I64LeU();
        Function.IfLikely();
        Function.LocalGet(WasmScratchLocal0);
        Function.LocalGet(WasmStackHostDeltaLocal);
        Function.I64Add();
        Function.LocalSet(WasmMemFastPtrLocal);
        EmitSpanLoad(Function, WasmMemFastPtrLocal, 0, Pop->Size);
        Function.LocalSet(WasmScratchLocal1);
        EmitSpanLoad(Function, WasmMemFastPtrLocal, ValueBytes, Pop->Size);
        Function.LocalSet(WasmScratchLocal2);
        Function.Else();
        Function.LocalGet(WasmScratchLocal0);
        Function.I64Const(WasmMemoryPageSize - 2 * ValueBytes);
        Function.LocalGet(WasmPageCacheLocal);
        Function.LocalGet(WasmMemorySeqReadTagLocal);
        FastMem->EmitCall(Function, WasmFastMemKind::ProbeReadSpan, 0);
        Function.LocalTee(WasmMemFastPtrLocal);
        Function.I64Eqz();
        Function.IfUnlikely();
        Function.LocalGet(WasmScratchLocal0);
        EmitGuestMemoryLoad(*this, Pop->Size, nullptr, 0, !HasMruPageCache);
        Function.LocalSet(WasmScratchLocal1);

        Function.LocalGet(WasmScratchLocal0);
        EmitStackPointerAdd(Function, ValueBytes);
        EmitGuestMemoryLoad(*this, Pop->Size, nullptr, 0, !HasMruPageCache);
        Function.LocalSet(WasmScratchLocal2);
        Function.Else();
        EmitSpanLoad(Function, WasmMemFastPtrLocal, 0, Pop->Size);
        Function.LocalSet(WasmScratchLocal1);
        EmitSpanLoad(Function, WasmMemFastPtrLocal, ValueBytes, Pop->Size);
        Function.LocalSet(WasmScratchLocal2);
        Function.End();
        Function.End();
      } else {
        Function.I64Const(WasmMemoryPageSize - 2 * ValueBytes);
        Function.LocalGet(WasmPageCacheLocal);
        Function.LocalGet(WasmMemorySeqReadTagLocal);
        FastMem->EmitCall(Function, WasmFastMemKind::ProbeReadSpan, 0);
        Function.LocalTee(WasmMemFastPtrLocal);
        Function.I64Eqz();
        Function.IfUnlikely();
        Function.LocalGet(WasmScratchLocal0);
        EmitGuestMemoryLoad(*this, Pop->Size, nullptr, 0, !HasMruPageCache);
        Function.LocalSet(WasmScratchLocal1);

        Function.LocalGet(WasmScratchLocal0);
        EmitStackPointerAdd(Function, ValueBytes);
        EmitGuestMemoryLoad(*this, Pop->Size, nullptr, 0, !HasMruPageCache);
        Function.LocalSet(WasmScratchLocal2);
        Function.Else();
        EmitSpanLoad(Function, WasmMemFastPtrLocal, 0, Pop->Size);
        Function.LocalSet(WasmScratchLocal1);
        EmitSpanLoad(Function, WasmMemFastPtrLocal, ValueBytes, Pop->Size);
        Function.LocalSet(WasmScratchLocal2);
        Function.End();
      }
    } else {
      EmitGuestMemoryLoad(*this, Pop->Size, nullptr, 0, !HasMruPageCache);
      Function.LocalSet(WasmScratchLocal1);

      if (Value1Local == AddressLocal) {
        // First pop overwrote RSP, so the second pop reads from the newly loaded RSP.
        Function.LocalGet(WasmScratchLocal1);
        NormalizeIntegerTop(Function, IROp->Size);
        Function.LocalTee(WasmScratchLocal0);
        EmitGuestMemoryLoad(*this, Pop->Size, nullptr, 0, !HasMruPageCache);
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
      EmitGuestMemoryLoad(*this, Pop->Size, nullptr, 0, !HasMruPageCache);
      Function.LocalSet(WasmScratchLocal2);
    }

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
