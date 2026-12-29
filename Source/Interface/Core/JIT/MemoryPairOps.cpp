// SPDX-License-Identifier: MIT

#include "IRCompiler.h"
#include "PureStoreSpanProbe.h"

#include <bit>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
#if defined(WAFEX_SNAPSHOT_COMPILER)
// Coalesced same-page span checks use the snapshot compiler’s MRU locals.
bool EmitSamePageSpanPreCheck(LoweringContext& Context, bool IsLoad, uint32_t BaseLocal, uint32_t SpanEnd);
#endif

namespace {
uint32_t PairElementBytes(IR::RegClass Class, IR::OpSize Size) {
  if (Class == IR::RegClass::GPR) {
    switch (Size) {
    case IR::OpSize::i32Bit: return 4;
    case IR::OpSize::i64Bit: return 8;
    default: Require(false, "Wasm64 GPR pair memory op does not support size {}", static_cast<uint8_t>(Size)); return 0;
    }
  }

  Require(Class == IR::RegClass::FPR, "Wasm64 pair memory op does not support register class {}", static_cast<uint32_t>(Class));
  switch (Size) {
  case IR::OpSize::i32Bit: return 4;
  case IR::OpSize::i64Bit: return 8;
  case IR::OpSize::i128Bit: return 16;
  default: Require(false, "Wasm64 FPR pair memory op does not support size {}", static_cast<uint8_t>(Size)); return 0;
  }
}

int64_t PairOffset(uint32_t Offset) {
  return static_cast<int64_t>(std::bit_cast<int32_t>(Offset));
}

bool IsPairRegisterClass(IR::RegClass RegisterClass, IR::RegClass PairClass) {
  if (RegisterClass == PairClass) {
    return true;
  }
  return (PairClass == IR::RegClass::GPR && RegisterClass == IR::RegClass::GPRFixed) ||
         (PairClass == IR::RegClass::FPR && RegisterClass == IR::RegClass::FPRFixed);
}

uint32_t RequirePairOutputLocal(IR::OrderedNodeWrapper Output, IR::RegClass PairClass, const char* OutputName) {
  Require(Output.IsImmediate(), "Wasm64 pair load {} output is not a physical register", OutputName);
  const IR::PhysicalRegister Register(Output);
  Require(IsPairRegisterClass(Register.AsRegClass(), PairClass), "Wasm64 pair load {} class does not match pair class", OutputName);
  return LocalForRegister(Register);
}

void EmitPairFPRValue(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Value) {
  Require(!Value.IsInvalid(), "Wasm64 pair store received an invalid FPR value");
  const IR::PhysicalRegister Register = Value.IsImmediate() ? IR::PhysicalRegister(Value) : IR::PhysicalRegister(IR.GetNode(Value));
  Require(Register.AsRegClass() == IR::RegClass::FPR || Register.AsRegClass() == IR::RegClass::FPRFixed,
          "Wasm64 pair store vector operand is not assigned to an FPR local");

  if (Register.AsRegClass() == IR::RegClass::FPR) {
    Require(Register.Reg < WasmFPRLocalCount, "Wasm64 allocated pair-store FPR operand {} is out of range", Register.Reg);
  } else {
    Require(Register.Reg < Wasm64FixedFPRCount, "Wasm64 fixed pair-store FPR operand {} is out of range", Register.Reg);
  }

  if (!Value.IsImmediate()) {
    const auto* Header = IR.GetOp<IR::IROp_Header>(Value);
    Require(Header->Size == IR::OpSize::i32Bit || Header->Size == IR::OpSize::i64Bit || Header->Size == IR::OpSize::i128Bit,
            "Wasm64 pair store vector operand has unsupported SSA size {}", static_cast<uint8_t>(Header->Size));
  }

  Function.LocalGet(LocalForRegister(Register));
}

void EmitPairEffectiveAddress(CodeEmitter::FunctionEmitter& Function, int64_t Offset) {
  Function.LocalGet(WasmScratchLocal0);
  if (Offset != 0) {
    Function.I64Const(Offset);
    Function.I64Add();
  }
}

void EmitPairLoad(LoweringContext& Context, IR::RegClass Class, IR::OpSize Size, int64_t ElementOffset) {
  uint32_t FlatDisp = 0;
  if (Context.SystemImports != nullptr && Context.SystemImports->DirectFlatGuestMemory &&
      ElementOffset > 0 && ElementOffset <= 0x7fffffffLL) {
    FlatDisp = static_cast<uint32_t>(ElementOffset);
    Context.Function.LocalGet(WasmScratchLocal0);
  } else {
    EmitPairEffectiveAddress(Context.Function, ElementOffset);
  }
  if (Class == IR::RegClass::GPR) {
    EmitGuestMemoryLoad(Context, Size, nullptr, FlatDisp);
    return;
  }

  EmitGuestMemoryVectorLoad(Context, Size, FlatDisp);
}

void EmitPairStore(LoweringContext& Context, IR::RegClass Class, IR::OpSize Size, IR::OrderedNodeWrapper Value, int64_t ElementOffset) {
  auto& Function = Context.Function;
  uint32_t FlatDisp = 0;
  if (Context.SystemImports != nullptr && Context.SystemImports->DirectFlatGuestMemory &&
      ElementOffset > 0 && ElementOffset <= 0x7fffffffLL) {
    FlatDisp = static_cast<uint32_t>(ElementOffset);
    Function.LocalGet(WasmScratchLocal0);
  } else {
    EmitPairEffectiveAddress(Function, ElementOffset);
  }

  if (Class == IR::RegClass::GPR) {
    EmitValue(Function, Context.IR, Value, Context.GuestEntry);
    EmitGuestMemoryStore(Context, Size, nullptr, FlatDisp);
    return;
  }

  EmitPairFPRValue(Function, Context.IR, Value);
  EmitGuestMemoryVectorStore(Context, Size, FlatDisp);
}

// H2-w389: Compute a non-speculative [0, SpanEnd) single-page bound for a
// same-base memory pair (strictly IsLoad-separated; returns 0 if negative or >4096).
#if defined(WAFEX_SNAPSHOT_COMPILER)
uint32_t ComputeSamePagePairSpanEnd(int64_t FirstOff, int64_t SecondOff, uint32_t Width) noexcept {
  if (Width == 0 || FirstOff < 0 || SecondOff < 0 || FirstOff > 4096 || SecondOff > 4096) {
    return 0;
  }
  const int64_t End1 = FirstOff + static_cast<int64_t>(Width);
  const int64_t End2 = SecondOff + static_cast<int64_t>(Width);
  const int64_t MaxEnd = (End1 > End2) ? End1 : End2;
  return (MaxEnd > 0 && MaxEnd <= 4096) ? static_cast<uint32_t>(MaxEnd) : 0u;
}

bool TryBeginCoalescedPairSpan(LoweringContext& Context, bool IsLoad, uint32_t BaseLocal,
                                                int64_t FirstOff, int64_t SecondOff, uint32_t Width) {
  const uint32_t SpanEnd = ComputeSamePagePairSpanEnd(FirstOff, SecondOff, Width);
  if (SpanEnd == 0 || !Context.HasMruPageCache) {
    return false;
  }
  return EmitSamePageSpanPreCheck(Context, IsLoad, BaseLocal, SpanEnd);
}
#else
// The regular backend emits the two checked accesses independently.
constexpr bool TryBeginCoalescedPairSpan(LoweringContext&, bool, uint32_t, int64_t, int64_t, uint32_t) noexcept {
  return false;
}
#endif

void ArmCoalescedPairAccess(LoweringContext& Context, bool IsLoad, uint32_t BaseLocal, int64_t Off) noexcept {
  // H2-w398: Reject BaseLocal==UINT32_MAX and Off>=4096 (any access with Width>=1 at Off==4096 crosses page).
  if (BaseLocal != UINT32_MAX && Off >= 0 && Off < 4096) {
    Context.ActiveCoalescedSpan = {BaseLocal, static_cast<uint32_t>(Off), IsLoad};
  } else {
    Context.ActiveCoalescedSpan.Clear();
  }
}
} // namespace

void EmitMemoryPair(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp != nullptr, "Wasm64 pair memory emitter received null IR op");
  const bool IsLoad = IROp->Op == IR::IROps::OP_LOADMEMPAIR;
  Require(IsLoad || IROp->Op == IR::IROps::OP_STOREMEMPAIR, "Wasm64 pair memory emitter received unsupported IR opcode");

  auto& Function = Context.Function;
  IR::OrderedNodeWrapper Addr {};
  IR::RegClass Class {};
  uint32_t Offset {};
  IR::OrderedNodeWrapper Value1 {};
  IR::OrderedNodeWrapper Value2 {};
  if (IsLoad) {
    const auto* Pair = Context.IR.GetOp<IR::IROp_LoadMemPair>(CodeNode);
    Require(Pair != nullptr, "Wasm64 LoadMemPair missing payload");
    Addr = Pair->Addr;
    Class = Pair->Class;
    Offset = Pair->Offset;
  } else {
    const auto* Pair = Context.IR.GetOp<IR::IROp_StoreMemPair>(CodeNode);
    Require(Pair != nullptr, "Wasm64 StoreMemPair missing payload");
    Addr = Pair->Addr;
    Class = Pair->Class;
    Offset = Pair->Offset;
    Value1 = Pair->Value1;
    Value2 = Pair->Value2;
  }
  Require(!Addr.IsInvalid(), "Wasm64 pair memory emitter received invalid address");

  const uint32_t ElementBytes = PairElementBytes(Class, IROp->Size);
  const int64_t SignedOffset = PairOffset(Offset);

  // Keep the original base alive before writing either output. The IR offset
  // is a signed 32-bit displacement stored in a u32 field by the schema.
  EmitMemoryAddress(Function, Context.IR, Addr, IR::OrderedNodeWrapper {}, IR::MemOffsetType::SXTX, 1, Context.GuestEntry);
  Function.LocalSet(WasmScratchLocal0);

  constexpr uint64_t kPairPageSize = 4096u;
  constexpr uint64_t kPairPageMask = 4095u;
  constexpr uint32_t kFprPairBytes = 32u;
  constexpr uint64_t kFprPairMaxOffset = kPairPageSize - kFprPairBytes;
  const bool CanInlineFpr256 =
    Class == IR::RegClass::FPR && ElementBytes == 16 &&
    Context.GuestAddressSize == IR::OpSize::i64Bit &&
    Context.SystemImports != nullptr && !Context.SystemImports->DirectFlatGuestMemory;

  auto IsStackPairBase = [&](uint32_t BaseLocal) noexcept {
    if (!Context.HasHoistedStackPage) {
      return false;
    }
    const bool IsX86Stack = (Context.StackBaseLocal == (WasmFixedRegisterLocalBase + FEXCore::X86State::REG_RSP));
    return (BaseLocal == Context.StackBaseLocal) ||
           (IsX86Stack && BaseLocal == (WasmFixedRegisterLocalBase + FEXCore::X86State::REG_RBP));
  };

  auto EmitPairPageCheck = [&](uint32_t PageLocal, uint32_t DeltaLocal, uint32_t DoneDepth) {
    Function.LocalGet(WasmMemFastAddrLocal);
    Function.LocalGet(PageLocal);
    Function.I64Sub();
    Function.I64Const(static_cast<int64_t>(kFprPairMaxOffset));
    Function.I64LeU();
    Function.IfLikely();
    Function.LocalGet(WasmMemFastAddrLocal);
    Function.LocalGet(DeltaLocal);
    Function.I64Add();
    Function.LocalSet(WasmMemFastPtrLocal);
    Require(Function.Br(Function.CurrentControlDepth() - DoneDepth), "Wasm64 pair MRU hit branch");
    Function.End();
  };

  auto EmitPairProbeUpdate = [&](uint32_t PageLocal, uint32_t DeltaLocal, bool ShiftMru2) {
    if (ShiftMru2) {
      Function.LocalGet(WasmMruReadPageLocal);
      Function.LocalSet(WasmMruRead2PageLocal);
      Function.LocalGet(WasmMruReadDeltaLocal);
      Function.LocalSet(WasmMruRead2DeltaLocal);
    }
    Function.LocalGet(WasmMemFastAddrLocal);
    Function.I64Const(std::bit_cast<int64_t>(~kPairPageMask));
    Function.I64And();
    Function.LocalSet(PageLocal);
    Function.LocalGet(WasmMemFastPtrLocal);
    Function.LocalGet(WasmMemFastAddrLocal);
    Function.I64Sub();
    Function.LocalSet(DeltaLocal);
    Context.InvalidateVerifiedSpansForDelta(DeltaLocal);
    if (ShiftMru2) {
      Context.InvalidateVerifiedSpansForDelta(WasmMruRead2DeltaLocal);
    }
  };

  if (IsLoad) {
    const auto* Pair = Context.IR.GetOp<IR::IROp_LoadMemPair>(CodeNode);
    const uint32_t Out1 = RequirePairOutputLocal(Pair->OutValue1, Class, "first");
    const uint32_t Out2 = RequirePairOutputLocal(Pair->OutValue2, Class, "second");
    const int64_t FirstOffset = SignedOffset;
    const int64_t SecondOffset = SignedOffset + ElementBytes;
    if (CanInlineFpr256 && (Context.HasHoistedStackPage || (Context.HasMruPageCache && Context.FastMem))) {
      const uint32_t BaseLocal = Context.ResolveBaseLocal(Addr);
      const bool UseStack = IsStackPairBase(BaseLocal);
      if (UseStack || (Context.HasMruPageCache && Context.FastMem)) {
        EmitPairEffectiveAddress(Function, FirstOffset);
        Function.LocalSet(WasmMemFastAddrLocal);
        Function.Block(); // $end
        const uint32_t EndDepth = Function.CurrentControlDepth();
        Function.Block(); // $hit (WasmMemFastPtrLocal holds valid readable 32B host ptr)
        const uint32_t HitDepth = Function.CurrentControlDepth();
        if (UseStack) {
          EmitPairPageCheck(WasmStackGuestPageLocal, WasmStackHostDeltaLocal, HitDepth);
          EmitPairEffectiveAddress(Function, FirstOffset);
          EmitGuestMemoryVectorLoad(Context, IROp->Size, 0, !Context.HasMruPageCache);
          EmitPairEffectiveAddress(Function, SecondOffset);
          EmitGuestMemoryVectorLoad(Context, IROp->Size, 0, !Context.HasMruPageCache);
          Function.LocalSet(Out2);
          Function.LocalSet(Out1);
          Require(Function.Br(Function.CurrentControlDepth() - EndDepth), "Wasm64 pair stack miss exit");
        } else if (Context.HasMultiPageBucketMru) {
          const uint32_t Bucket = LoweringContext::ExtractStaticPageBucket(Context.IR, Addr, IR::OrderedNodeWrapper {});
          const auto [BucketPageLocal, BucketDeltaLocal] = LoweringContext::GetBucketReadMruLocals(Bucket);
          EmitPairPageCheck(BucketPageLocal, BucketDeltaLocal, HitDepth);
          Function.LocalGet(WasmMemFastAddrLocal);
          Function.I64Const(static_cast<int64_t>(kFprPairMaxOffset));
          Function.LocalGet(WasmPageCacheLocal);
          Function.LocalGet(WasmMemorySeqReadTagLocal);
          Context.FastMem->EmitCall(Function, WasmFastMemKind::ProbeReadSpan, 0);
          Function.LocalTee(WasmMemFastPtrLocal);
          Function.I64Eqz();
          Function.IfUnlikely();
          EmitPairEffectiveAddress(Function, FirstOffset);
          EmitGuestMemoryVectorLoad(Context, IROp->Size, 0, false);
          EmitPairEffectiveAddress(Function, SecondOffset);
          EmitGuestMemoryVectorLoad(Context, IROp->Size, 0, false);
          Function.LocalSet(Out2);
          Function.LocalSet(Out1);
          Require(Function.Br(Function.CurrentControlDepth() - EndDepth), "Wasm64 pair bucket miss exit");
          Function.End();
          EmitPairProbeUpdate(BucketPageLocal, BucketDeltaLocal, false);
        } else {
          const IR::PhysicalRegister Reg =
            Addr.IsImmediate() ? IR::PhysicalRegister(Addr) : IR::PhysicalRegister(Context.IR.GetNode(Addr));
          const bool FallbackPreferWrite = Reg.AsRegClass() == IR::RegClass::GPRFixed &&
                                           (Reg.Reg == FEXCore::X86State::REG_RBP || Reg.Reg == FEXCore::X86State::REG_RSP);
          uint32_t FirstPageLocal = 0, FirstDeltaLocal = 0, SecondPageLocal = 0, SecondDeltaLocal = 0;
          Context.GetReadMruLocals(BaseLocal, FallbackPreferWrite,
                                   FirstPageLocal, FirstDeltaLocal, SecondPageLocal, SecondDeltaLocal);
          const bool DirectQuadSlot =
            Context.IsQuadReadMruBase(BaseLocal) && !Context.IsStoreBaseLocal(BaseLocal) && !FallbackPreferWrite;
          EmitPairPageCheck(FirstPageLocal, FirstDeltaLocal, HitDepth);
          if (!DirectQuadSlot && SecondPageLocal != FirstPageLocal) {
            EmitPairPageCheck(SecondPageLocal, SecondDeltaLocal, HitDepth);
          }
          Function.LocalGet(WasmMemFastAddrLocal);
          Function.I64Const(static_cast<int64_t>(kFprPairMaxOffset));
          Function.LocalGet(WasmPageCacheLocal);
          Function.LocalGet(WasmMemorySeqReadTagLocal);
          Context.FastMem->EmitCall(Function, WasmFastMemKind::ProbeReadSpan, 0);
          Function.LocalTee(WasmMemFastPtrLocal);
          Function.I64Eqz();
          Function.IfUnlikely();
          EmitPairEffectiveAddress(Function, FirstOffset);
          EmitGuestMemoryVectorLoad(Context, IROp->Size, 0, false);
          EmitPairEffectiveAddress(Function, SecondOffset);
          EmitGuestMemoryVectorLoad(Context, IROp->Size, 0, false);
          Function.LocalSet(Out2);
          Function.LocalSet(Out1);
          Require(Function.Br(Function.CurrentControlDepth() - EndDepth), "Wasm64 pair MRU miss exit");
          Function.End();
          EmitPairProbeUpdate(DirectQuadSlot ? FirstPageLocal : WasmMruReadPageLocal,
                              DirectQuadSlot ? FirstDeltaLocal : WasmMruReadDeltaLocal,
                              !DirectQuadSlot);
        }
        Function.End(); // $hit — single shared v128.load(0/16) sequence!
        Function.LocalGet(WasmMemFastPtrLocal);
        Require(Function.V128Load(0, 0), "Wasm64 pair load128 lo");
        Function.LocalGet(WasmMemFastPtrLocal);
        Require(Function.V128Load(16, 0), "Wasm64 pair load128 hi");
        Function.LocalSet(Out2);
        Function.LocalSet(Out1);
        Function.End(); // $end
        return;
      }
    }
    // H2-w390: Coalesced single-page pair read fast path (strictly IsLoad==true;
    // falls back to per-element EmitPairLoad on miss with exact fault RIP/RFLAGS).
    if (Context.HasMruPageCache && Context.GuestAddressSize == IR::OpSize::i64Bit &&
        Context.SystemImports != nullptr && !Context.SystemImports->DirectFlatGuestMemory &&
        TryBeginCoalescedPairSpan(Context, true, Context.ResolveBaseLocal(Addr),
                                  FirstOffset, SecondOffset, static_cast<uint32_t>(ElementBytes))) {
      const uint32_t PairBaseLocal = Context.ResolveBaseLocal(Addr);
      Function.If();
      ArmCoalescedPairAccess(Context, true, PairBaseLocal, FirstOffset);
      EmitPairLoad(Context, Class, IROp->Size, FirstOffset);
      ArmCoalescedPairAccess(Context, true, PairBaseLocal, SecondOffset);
      EmitPairLoad(Context, Class, IROp->Size, SecondOffset);
      Function.LocalSet(Out2);
      Function.LocalSet(Out1);
      Function.Else();
      Context.ClearProvenPageSpans();
      EmitPairLoad(Context, Class, IROp->Size, FirstOffset);
      EmitPairLoad(Context, Class, IROp->Size, SecondOffset);
      Function.LocalSet(Out2);
      Function.LocalSet(Out1);
      Function.End();
      Context.ClearProvenPageSpans();
      return;
    }
    EmitPairLoad(Context, Class, IROp->Size, FirstOffset);
    EmitPairLoad(Context, Class, IROp->Size, SecondOffset);
    Function.LocalSet(Out2);
    Function.LocalSet(Out1);
    return;
  }

  const int64_t FirstOffset = SignedOffset;
  const int64_t SecondOffset = SignedOffset + ElementBytes;
  if (CanInlineFpr256 && (Context.HasHoistedStackPage || (Context.HasMruPageCache && Context.FastMem))) {
    const uint32_t BaseLocal = Context.ResolveBaseLocal(Addr);
    const bool UseStack = IsStackPairBase(BaseLocal);
    if (UseStack || (Context.HasMruPageCache && Context.FastMem)) {
      EmitPairEffectiveAddress(Function, FirstOffset);
      Function.LocalSet(WasmMemFastAddrLocal);
      Function.Block(); // $end
      const uint32_t EndDepth = Function.CurrentControlDepth();
      Function.Block(); // $hit (WasmMemFastPtrLocal holds valid writable 32B host ptr)
      const uint32_t HitDepth = Function.CurrentControlDepth();
      if (UseStack) {
        EmitPairPageCheck(WasmStackGuestPageLocal, WasmStackHostDeltaLocal, HitDepth);
        if (Context.SystemImports->MemoryStore.has_value()) {
          EmitPairEffectiveAddress(Function, FirstOffset);
          EmitWideStoreSpanPreProbe(Context, kFprPairBytes);
        }
        EmitPairEffectiveAddress(Function, FirstOffset);
        EmitPairFPRValue(Function, Context.IR, Value1);
        EmitGuestMemoryVectorStore(Context, IROp->Size, 0, !Context.HasMruPageCache);
        EmitPairEffectiveAddress(Function, SecondOffset);
        EmitPairFPRValue(Function, Context.IR, Value2);
        EmitGuestMemoryVectorStore(Context, IROp->Size, 0, !Context.HasMruPageCache);
        Require(Function.Br(Function.CurrentControlDepth() - EndDepth), "Wasm64 pair stack store miss exit");
      } else {
        const auto [WritePageLocal, WriteDeltaLocal] = Context.GetWriteMruLocals(BaseLocal);
        EmitPairPageCheck(WritePageLocal, WriteDeltaLocal, HitDepth);
        EmitInlinePureStoreSpanProbe(Function, WasmMemFastAddrLocal, kFprPairMaxOffset,
                                     WasmMemFastPtrLocal, WasmPageCacheLocal, WasmMemorySeqReadTagLocal);
        Function.LocalGet(WasmMemFastPtrLocal);
        Function.I64Eqz();
        Function.IfUnlikely();
        if (Context.SystemImports->MemoryStore.has_value()) {
          EmitPairEffectiveAddress(Function, FirstOffset);
          EmitWideStoreSpanPreProbe(Context, kFprPairBytes);
        }
        EmitPairEffectiveAddress(Function, FirstOffset);
        EmitPairFPRValue(Function, Context.IR, Value1);
        EmitGuestMemoryVectorStore(Context, IROp->Size, 0, false);
        EmitPairEffectiveAddress(Function, SecondOffset);
        EmitPairFPRValue(Function, Context.IR, Value2);
        EmitGuestMemoryVectorStore(Context, IROp->Size, 0, false);
        Require(Function.Br(Function.CurrentControlDepth() - EndDepth), "Wasm64 pair write miss exit");
        Function.End();
        EmitPairProbeUpdate(WritePageLocal, WriteDeltaLocal, false);
      }
      Function.End(); // $hit — single shared v128.store(0/16) sequence!
      Function.LocalGet(WasmMemFastPtrLocal);
      EmitPairFPRValue(Function, Context.IR, Value1);
      Require(Function.V128Store(0, 0), "Wasm64 pair store128 lo");
      Function.LocalGet(WasmMemFastPtrLocal);
      EmitPairFPRValue(Function, Context.IR, Value2);
      Require(Function.V128Store(16, 0), "Wasm64 pair store128 hi");
      Function.End(); // $end
      return;
    }
  }
  const uint32_t PairBytes = ElementBytes * 2u;
  if (PairBytes > 8u && PairBytes <= 1024u &&
      Context.SystemImports != nullptr && !Context.SystemImports->DirectFlatGuestMemory &&
      Context.SystemImports->MemoryStore.has_value()) {
    EmitPairEffectiveAddress(Function, FirstOffset);
    EmitWideStoreSpanPreProbe(Context, PairBytes);
  }
  // H2-w390: Coalesced single-page pair write fast path (strictly IsLoad==false;
  // ProvenReadPageSpan NEVER satisfies writes; exact fallback on miss).
  if (Context.HasMruPageCache && Context.GuestAddressSize == IR::OpSize::i64Bit &&
      Context.SystemImports != nullptr && !Context.SystemImports->DirectFlatGuestMemory &&
      TryBeginCoalescedPairSpan(Context, false, Context.ResolveBaseLocal(Addr),
                                FirstOffset, SecondOffset, static_cast<uint32_t>(ElementBytes))) {
    const uint32_t PairBaseLocal = Context.ResolveBaseLocal(Addr);
    Function.If();
    ArmCoalescedPairAccess(Context, false, PairBaseLocal, FirstOffset);
    EmitPairStore(Context, Class, IROp->Size, Value1, FirstOffset);
    ArmCoalescedPairAccess(Context, false, PairBaseLocal, SecondOffset);
    EmitPairStore(Context, Class, IROp->Size, Value2, SecondOffset);
    Function.Else();
    Context.ClearProvenPageSpans();
    EmitPairStore(Context, Class, IROp->Size, Value1, FirstOffset);
    EmitPairStore(Context, Class, IROp->Size, Value2, SecondOffset);
    Function.End();
    Context.ClearProvenPageSpans();
    return;
  }
  EmitPairStore(Context, Class, IROp->Size, Value1, FirstOffset);
  EmitPairStore(Context, Class, IROp->Size, Value2, SecondOffset);
}

} // namespace FEXCore::CPU::Wasm64
