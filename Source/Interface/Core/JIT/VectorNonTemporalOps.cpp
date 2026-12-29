// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "PureStoreSpanProbe.h"
#include "Interface/Core/Runtime/GuestMemoryCache.h"

#include <bit>
#include <cstdint>
#include <signal.h>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr const char* Operation = "VStoreNonTemporal";

  void RequireGPRAddress(const IR::IRListView& IR, IR::OrderedNodeWrapper Address, const char* OpName) {
    Require(!Address.IsInvalid(), "Wasm64 {} received an invalid memory address", OpName);

    bool IsInlineAddress = false;
    if (!Address.IsImmediate()) {
      const auto* Header = IR.GetOp<IR::IROp_Header>(Address);
      Require(Header->Size == IR::OpSize::i32Bit || Header->Size == IR::OpSize::i64Bit, "Wasm64 {} address must be an i32 or i64 GPR", OpName);
      IsInlineAddress = Header->Op == IR::IROps::OP_INLINECONSTANT || Header->Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET;
    }

    if (!IsInlineAddress) {
      const IR::PhysicalRegister Register = Address.IsImmediate() ? IR::PhysicalRegister(Address) : IR::PhysicalRegister(IR.GetNode(Address));
      Require(Register.AsRegClass() == IR::RegClass::GPR || Register.AsRegClass() == IR::RegClass::GPRFixed,
              "Wasm64 {} address must use a GPR local", OpName);
    }
  }

  void RequireVector128(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, const char* OpName) {
    Require(!Value.IsInvalid(), "Wasm64 {} received an invalid vector value", OpName);
    if (!Value.IsImmediate()) {
      const auto* Header = IR.GetOp<IR::IROp_Header>(Value);
      Require(Header->Size == IR::OpSize::i128Bit, "Wasm64 {} requires an i128 source vector", OpName);
    }
  }

  void EmitEffectiveAddress(LoweringContext& Context, IR::OrderedNodeWrapper Address, int8_t Offset) {
    EmitValue(Context.Function, Context.IR, Address, Context.GuestEntry);
    if (Offset != 0) {
      Context.Function.I64Const(static_cast<int64_t>(Offset));
      Context.Function.I64Add();
    }
    Context.Function.LocalSet(WasmScratchLocal0);
  }

  void EmitAlignmentCheck(LoweringContext& Context, uint32_t Alignment) {
    auto& Function = Context.Function;
    Function.LocalGet(WasmScratchLocal0);
    Function.I32WrapI64();
    Function.I32Const(static_cast<int32_t>(Alignment - 1));
    Function.I32And();
    Function.IfUnlikely();
    EmitGuestFaultExit(Context,
                       IR::BreakDefinition {
                         .ErrorRegister = 0,
                         .Signal = SIGSEGV,
                         .TrapNumber = FEXCore::X86State::X86_TRAPNO_GP,
                         .si_code = SI_KERNEL,
                       },
                       true);
    Function.End();
  }

  void EmitSingleStore(LoweringContext& Context, const IR::IROp_Header* IROp, const IR::IROp_VStoreNonTemporal* Op) {
    Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 VStoreNonTemporal supports only i128 stores; i256 requires a split pair");
    RequireGPRAddress(Context.IR, Op->Addr, Operation);
    RequireVector128(Context.IR, Op->Value, Operation);

    EmitEffectiveAddress(Context, Op->Addr, Op->Offset);
    EmitAlignmentCheck(Context, 16);

    auto& Function = Context.Function;
    if (Context.HasMruPageCache && Context.FastMem && Context.GuestAddressSize == IR::OpSize::i64Bit) {
      const auto [WritePageLocal, WriteDeltaLocal] = Context.HasMultiPageBucketMru
        ? LoweringContext::GetBucketWriteMruLocals(
            LoweringContext::ExtractStaticPageBucket(Context.IR, Op->Addr, IR::OrderedNodeWrapper {}, Op->Offset))
        : Context.GetWriteMruLocals(Context.ResolveBaseLocal(Op->Addr));
      Function.LocalGet(WasmScratchLocal0);
      Function.LocalTee(WasmMemFastAddrLocal);
      Function.LocalGet(WritePageLocal);
      Function.I64Sub();
      Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - 16));
      Function.I64LeU();
      Function.IfLikely();
      Function.LocalGet(WasmMemFastAddrLocal);
      Function.LocalGet(WriteDeltaLocal);
      Function.I64Add();
      EmitFPRValue(Function, Context.IR, Op->Value);
      Require(Function.V128Store(0, 0), "Wasm64 MRU non-temporal vector store128");
      Function.Else();
      EmitInlinePureStoreSpanProbe(Function, WasmMemFastAddrLocal, WasmMemoryPageSize - 16,
                                   WasmMemFastPtrLocal, WasmPageCacheLocal, WasmMemorySeqReadTagLocal);
      Function.LocalGet(WasmMemFastPtrLocal);
      Function.I64Eqz();
      Function.IfUnlikely();
      Function.LocalGet(WasmMemFastAddrLocal);
      EmitFPRValue(Function, Context.IR, Op->Value);
      EmitGuestMemoryVectorStore(Context, IROp->Size, 0, false);
      Function.Else();
      Function.LocalGet(WasmMemFastAddrLocal);
      Function.I64Const(std::bit_cast<int64_t>(~WasmMemoryPageMask));
      Function.I64And();
      Function.LocalSet(WritePageLocal);
      Function.LocalGet(WasmMemFastPtrLocal);
      Function.LocalGet(WasmMemFastAddrLocal);
      Function.I64Sub();
      Function.LocalSet(WriteDeltaLocal);
      Context.InvalidateVerifiedSpansForDelta(WriteDeltaLocal);
      Function.LocalGet(WasmMemFastPtrLocal);
      EmitFPRValue(Function, Context.IR, Op->Value);
      Require(Function.V128Store(0, 0), "Wasm64 MRU refill non-temporal vector store128");
      Function.End();
      Function.End();
      return;
    }

    Function.LocalGet(WasmScratchLocal0);
    EmitFPRValue(Function, Context.IR, Op->Value);
    EmitGuestMemoryVectorStore(Context, IROp->Size);
  }

  void EmitPairStore(LoweringContext& Context, const IR::IROp_VStoreNonTemporalPair* Op) {
    RequireGPRAddress(Context.IR, Op->Addr, "VStoreNonTemporalPair");
    RequireVector128(Context.IR, Op->ValueLow, "VStoreNonTemporalPair");
    RequireVector128(Context.IR, Op->ValueHigh, "VStoreNonTemporalPair");

    // Capture the effective base and both source vectors before the first
    // write. The dedicated system vector local temporarily holds the high
    // half while the low half is stored. The full 256-bit instruction
    // requires 32-byte alignment before either half is written.
    EmitEffectiveAddress(Context, Op->Addr, Op->Offset);
    EmitAlignmentCheck(Context, 32);

    auto& Function = Context.Function;
    if (Context.HasMruPageCache && Context.FastMem && Context.GuestAddressSize == IR::OpSize::i64Bit) {
      const auto [WritePageLocal, WriteDeltaLocal] = Context.HasMultiPageBucketMru
        ? LoweringContext::GetBucketWriteMruLocals(
            LoweringContext::ExtractStaticPageBucket(Context.IR, Op->Addr, IR::OrderedNodeWrapper {}, Op->Offset))
        : Context.GetWriteMruLocals(Context.ResolveBaseLocal(Op->Addr));
      EmitFPRValue(Function, Context.IR, Op->ValueHigh);
      Function.LocalSet(WasmSystemVectorLocal);
      Function.LocalGet(WasmScratchLocal0);
      Function.LocalTee(WasmMemFastAddrLocal);
      Function.LocalGet(WritePageLocal);
      Function.I64Sub();
      Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - 32));
      Function.I64LeU();
      Function.IfLikely();
      Function.LocalGet(WasmMemFastAddrLocal);
      Function.LocalGet(WriteDeltaLocal);
      Function.I64Add();
      Function.LocalTee(WasmMemFastPtrLocal);
      EmitFPRValue(Function, Context.IR, Op->ValueLow);
      Require(Function.V128Store(0, 0), "Wasm64 MRU non-temporal vector pair store low");
      Function.LocalGet(WasmMemFastPtrLocal);
      Function.LocalGet(WasmSystemVectorLocal);
      Require(Function.V128Store(16, 0), "Wasm64 MRU non-temporal vector pair store high");
      Function.Else();
      EmitInlinePureStoreSpanProbe(Function, WasmMemFastAddrLocal, WasmMemoryPageSize - 32,
                                   WasmMemFastPtrLocal, WasmPageCacheLocal, WasmMemorySeqReadTagLocal);
      Function.LocalGet(WasmMemFastPtrLocal);
      Function.I64Eqz();
      Function.IfUnlikely();
      Function.LocalGet(WasmMemFastAddrLocal);
      EmitFPRValue(Function, Context.IR, Op->ValueLow);
      EmitGuestMemoryVectorStore(Context, IR::OpSize::i128Bit, 0, false);
      Function.LocalGet(WasmMemFastAddrLocal);
      Function.I64Const(16);
      Function.I64Add();
      Function.LocalGet(WasmSystemVectorLocal);
      EmitGuestMemoryVectorStore(Context, IR::OpSize::i128Bit, 0, false);
      Function.Else();
      Function.LocalGet(WasmMemFastAddrLocal);
      Function.I64Const(std::bit_cast<int64_t>(~WasmMemoryPageMask));
      Function.I64And();
      Function.LocalSet(WritePageLocal);
      Function.LocalGet(WasmMemFastPtrLocal);
      Function.LocalGet(WasmMemFastAddrLocal);
      Function.I64Sub();
      Function.LocalSet(WriteDeltaLocal);
      Context.InvalidateVerifiedSpansForDelta(WriteDeltaLocal);
      Function.LocalGet(WasmMemFastPtrLocal);
      EmitFPRValue(Function, Context.IR, Op->ValueLow);
      Require(Function.V128Store(0, 0), "Wasm64 MRU refill non-temporal vector pair store low");
      Function.LocalGet(WasmMemFastPtrLocal);
      Function.LocalGet(WasmSystemVectorLocal);
      Require(Function.V128Store(16, 0), "Wasm64 MRU refill non-temporal vector pair store high");
      Function.End();
      Function.End();
      return;
    }

    if (Context.SystemImports && Context.SystemImports->DirectFlatGuestMemory) {
      Function.LocalGet(WasmScratchLocal0);
      EmitFPRValue(Function, Context.IR, Op->ValueLow);
      EmitGuestMemoryVectorStore(Context, IR::OpSize::i128Bit);

      Function.LocalGet(WasmScratchLocal0);
      EmitFPRValue(Function, Context.IR, Op->ValueHigh);
      EmitGuestMemoryVectorStore(Context, IR::OpSize::i128Bit, 16);
      return;
    }

    Function.LocalGet(WasmScratchLocal0);
    EmitFPRValue(Function, Context.IR, Op->ValueLow);
    EmitFPRValue(Function, Context.IR, Op->ValueHigh);
    Function.LocalSet(WasmSystemVectorLocal);
    EmitGuestMemoryVectorStore(Context, IR::OpSize::i128Bit);

    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(16);
    Function.I64Add();
    Function.LocalGet(WasmSystemVectorLocal);
    EmitGuestMemoryVectorStore(Context, IR::OpSize::i128Bit);
  }
} // namespace

void EmitVectorNonTemporal(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp != nullptr, "Wasm64 VStoreNonTemporal received null IR op");
  switch (IROp->Op) {
  case IR::IROps::OP_VSTORENONTEMPORAL: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VStoreNonTemporal>(CodeNode);
    Require(Op != nullptr, "Wasm64 VStoreNonTemporal missing payload");
    EmitSingleStore(Context, IROp, Op);
    return;
  }
  case IR::IROps::OP_VSTORENONTEMPORALPAIR: {
    Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 VStoreNonTemporalPair supports only i128 elements");
    const auto* Op = Context.IR.GetOp<IR::IROp_VStoreNonTemporalPair>(CodeNode);
    Require(Op != nullptr, "Wasm64 VStoreNonTemporalPair missing payload");
    EmitPairStore(Context, Op);
    return;
  }
  default: EmitUnsupported(IROp); return;
  }
}

uint32_t TryEmitVectorNonTemporalRun(LoweringContext& Context, IR::Ref FirstNode, const IR::IROp_Header* FirstOp,
                                     std::array<IR::Ref, 4>& ConsumedOut) {
  if (!FirstOp || FirstOp->Op != IR::IROps::OP_VSTORENONTEMPORAL || FirstOp->Size != IR::OpSize::i128Bit ||
      !Context.HasMruPageCache || !Context.FastMem || Context.GuestAddressSize != IR::OpSize::i64Bit) {
    return 0;
  }
  auto& IR = Context.IR;
  auto TryConst = [&](IR::OrderedNodeWrapper W, int64_t& Out) noexcept -> bool {
    if (W.IsInvalid() || W.IsImmediate()) {
      return false;
    }
    const auto* H = IR.GetOp<IR::IROp_Header>(W);
    if (H->Op == IR::IROps::OP_CONSTANT) {
      Out = static_cast<int64_t>(IR.GetOp<IR::IROp_Constant>(W)->Constant);
      return true;
    }
    if (H->Op == IR::IROps::OP_INLINECONSTANT) {
      Out = static_cast<int64_t>(IR.GetOp<IR::IROp_InlineConstant>(W)->Constant);
      return true;
    }
    return false;
  };
  auto ResolveBaseAndDisp = [&](IR::OrderedNodeWrapper Addr, int8_t ExtraOff,
                                uint32_t& BaseKeyOut, uint64_t& BaseIDOut,
                                uint64_t& DispOut) noexcept -> bool {
    uint64_t Total = static_cast<uint64_t>(static_cast<int64_t>(ExtraOff));
    IR::OrderedNodeWrapper Cur = Addr;
    for (int Depth = 0; Depth < 4; ++Depth) {
      if (Cur.IsInvalid()) {
        return false;
      }
      if (Cur.IsImmediate()) {
        BaseKeyOut = IR::PhysicalRegister(Cur).Raw;
        BaseIDOut = (UINT64_C(1) << 32) | static_cast<uint64_t>(BaseKeyOut);
        DispOut = Total;
        return BaseKeyOut != 0;
      }
      const auto* H = IR.GetOp<IR::IROp_Header>(Cur);
      if (H->Op == IR::IROps::OP_COPY && H->Size == IR::OpSize::i64Bit) {
        Cur = IR.GetOp<IR::IROp_Copy>(Cur)->Source;
        continue;
      }
      if (H->Op == IR::IROps::OP_ADD && H->Size == IR::OpSize::i64Bit) {
        const auto* Add = IR.GetOp<IR::IROp_Add>(Cur);
        int64_t C = 0;
        if (TryConst(Add->Src2, C)) {
          Total += static_cast<uint64_t>(C);
          Cur = Add->Src1;
          continue;
        }
        if (TryConst(Add->Src1, C)) {
          Total += static_cast<uint64_t>(C);
          Cur = Add->Src2;
          continue;
        }
        return false;
      }
      BaseKeyOut = IR::PhysicalRegister(IR.GetNode(Cur)).Raw;
      BaseIDOut = (UINT64_C(2) << 32) | static_cast<uint64_t>(Cur.ID().Value);
      DispOut = Total;
      return BaseKeyOut != 0;
    }
    return false;
  };

  struct RunEntry {
    IR::Ref Node;
    const IR::IROp_Header* Header;
    const IR::IROp_VStoreNonTemporal* Op;
  };
  const auto* FirstNT = IR.GetOp<IR::IROp_VStoreNonTemporal>(FirstNode);
  if (!FirstNT) {
    return 0;
  }
  uint32_t BaseKey = 0;
  uint64_t BaseID = 0;
  uint64_t BaseDisp = 0;
  if (!ResolveBaseAndDisp(FirstNT->Addr, FirstNT->Offset, BaseKey, BaseID, BaseDisp)) {
    return 0;
  }

  std::array<RunEntry, 4> Run {};
  Run[0] = {FirstNode, FirstOp, FirstNT};
  uint32_t Count = 1;

  auto It = IR.at(FirstNode);
  ++It;
  for (unsigned Steps = 0; Steps < 24 && It != IR.end() && Count < 4; ++Steps, ++It) {
    const auto [Node, Op] = *It;
    if (Op->Op == IR::IROps::OP_GUESTOPCODE || Op->Op == IR::IROps::OP_INLINECONSTANT ||
        Op->Op == IR::IROps::OP_CONSTANT || Op->Op == IR::IROps::OP_INVALIDATEFLAGS ||
        Op->Op == IR::IROps::OP_PREFETCH) {
      continue;
    }
    if (Op->Op == IR::IROps::OP_ADD || Op->Op == IR::IROps::OP_COPY) {
      // Allow address-computation intermediates as long as they do not overwrite BaseKey.
      if (IR::PhysicalRegister(Node).Raw == BaseKey) {
        break;
      }
      continue;
    }
    if (Op->Op != IR::IROps::OP_VSTORENONTEMPORAL || Op->Size != IR::OpSize::i128Bit) {
      break;
    }
    const auto* NT = IR.GetOp<IR::IROp_VStoreNonTemporal>(Node);
    if (!NT) {
      break;
    }
    uint32_t NextBaseKey = 0;
    uint64_t NextBaseID = 0;
    uint64_t NextDisp = 0;
    if (!ResolveBaseAndDisp(NT->Addr, NT->Offset, NextBaseKey, NextBaseID, NextDisp) ||
        NextBaseKey != BaseKey || NextBaseID != BaseID ||
        NextDisp != BaseDisp + static_cast<uint64_t>(Count) * 16u) {
      break;
    }
    Run[Count++] = {Node, Op, NT};
  }
  if (Count < 2) {
    return 0;
  }

  for (uint32_t I = 0; I < Count; ++I) {
    RequireGPRAddress(IR, Run[I].Op->Addr, Operation);
    RequireVector128(IR, Run[I].Op->Value, Operation);
    ConsumedOut[I] = Run[I].Node;
  }

  // Exact 16-byte alignment check ONCE per (BaseKey, BaseID, BaseDisp mod 16) run sequence
  // (e.g. glibc __memcpy_sse2_unaligned_erms 4-stream +0x0/+0x1000/+0x2000/+0x3000 movntdq).
  EmitEffectiveAddress(Context, FirstNT->Addr, FirstNT->Offset);
  const uint32_t DispMod16 = static_cast<uint32_t>(BaseDisp) & 15u;
  if (BaseKey == 0 || BaseID == 0 ||
      Context.VerifiedAlign16BaseKey != BaseKey ||
      Context.VerifiedAlign16BaseID != BaseID ||
      Context.VerifiedAlign16DispMod16 != DispMod16) {
    EmitAlignmentCheck(Context, 16);
    Context.VerifiedAlign16BaseKey = BaseKey;
    Context.VerifiedAlign16BaseID = BaseID;
    Context.VerifiedAlign16DispMod16 = DispMod16;
  }

  auto& Function = Context.Function;
  const uint32_t SpanBytes = Count * 16u;
  const auto [WritePageLocal, WriteDeltaLocal] = Context.HasMultiPageBucketMru
    ? LoweringContext::GetBucketWriteMruLocals(
        LoweringContext::ExtractStaticPageBucket(IR, FirstNT->Addr, IR::OrderedNodeWrapper {}, FirstNT->Offset))
    : Context.GetWriteMruLocals(Context.ResolveBaseLocal(FirstNT->Addr));

  Function.LocalGet(WasmScratchLocal0);
  Function.LocalTee(WasmMemFastAddrLocal);
  Function.LocalGet(WritePageLocal);
  Function.I64Sub();
  Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - SpanBytes));
  Function.I64LeU();
  Function.IfLikely();
  Function.LocalGet(WasmMemFastAddrLocal);
  Function.LocalGet(WriteDeltaLocal);
  Function.I64Add();
  Function.LocalSet(WasmMemFastPtrLocal);
  for (uint32_t I = 0; I < Count; ++I) {
    Function.LocalGet(WasmMemFastPtrLocal);
    EmitFPRValue(Function, IR, Run[I].Op->Value);
    Require(Function.V128Store(I * 16u, 0), "Wasm64 coalesced MRU non-temporal vector store128");
  }
  Function.Else();
  // Refill MRU once for the full span; on genuine page-crossing/fault, store each 16B
  // chunk directly from WasmScratchLocal0 + I*16 without touching any intermediate ADD/COPY local.
  EmitInlinePureStoreSpanProbe(Function, WasmMemFastAddrLocal, WasmMemoryPageSize - SpanBytes,
                               WasmMemFastPtrLocal, WasmPageCacheLocal, WasmMemorySeqReadTagLocal);
  Function.LocalGet(WasmMemFastPtrLocal);
  Function.I64Eqz();
  Function.IfUnlikely();
  for (uint32_t I = 0; I < Count; ++I) {
    Function.LocalGet(WasmScratchLocal0);
    if (I > 0) {
      Function.I64Const(static_cast<int64_t>(I * 16u));
      Function.I64Add();
    }
    EmitFPRValue(Function, IR, Run[I].Op->Value);
    EmitGuestMemoryVectorStore(Context, IR::OpSize::i128Bit, 0, false);
  }
  Function.Else();
  Function.LocalGet(WasmMemFastAddrLocal);
  Function.I64Const(std::bit_cast<int64_t>(~WasmMemoryPageMask));
  Function.I64And();
  Function.LocalSet(WritePageLocal);
  Function.LocalGet(WasmMemFastPtrLocal);
  Function.LocalGet(WasmMemFastAddrLocal);
  Function.I64Sub();
  Function.LocalSet(WriteDeltaLocal);
  Context.InvalidateVerifiedSpansForDelta(WriteDeltaLocal);
  for (uint32_t I = 0; I < Count; ++I) {
    Function.LocalGet(WasmMemFastPtrLocal);
    EmitFPRValue(Function, IR, Run[I].Op->Value);
    Require(Function.V128Store(I * 16u, 0), "Wasm64 coalesced MRU refill non-temporal vector store128");
  }
  Function.End();
  Function.End();
  return Count;
}
} // namespace FEXCore::CPU::Wasm64
