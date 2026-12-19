// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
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
    Function.I64Const(Alignment - 1);
    Function.I64And();
    Function.I64Eqz();
    Function.I32Eqz();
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
      Function.LocalGet(WasmMemFastAddrLocal);
      Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - 16));
      Function.LocalGet(WasmPageCacheLocal);
      Function.LocalGet(WasmMemorySeqReadTagLocal);
      Context.FastMem->EmitCall(Function, WasmFastMemKind::ProbeWriteSpan, 0);
      Function.LocalTee(WasmMemFastPtrLocal);
      Function.I64Eqz();
      Function.IfUnlikely();
      Function.LocalGet(WasmMemFastAddrLocal);
      EmitFPRValue(Function, Context.IR, Op->Value);
      EmitGuestMemoryVectorStore(Context, IROp->Size);
      Function.Else();
      Function.LocalGet(WasmMemFastAddrLocal);
      Function.I64Const(std::bit_cast<int64_t>(~WasmMemoryPageMask));
      Function.I64And();
      Function.LocalSet(WritePageLocal);
      Function.LocalGet(WasmMemFastPtrLocal);
      Function.LocalGet(WasmMemFastAddrLocal);
      Function.I64Sub();
      Function.LocalSet(WriteDeltaLocal);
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
      Function.LocalGet(WasmMemFastAddrLocal);
      Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - 32));
      Function.LocalGet(WasmPageCacheLocal);
      Function.LocalGet(WasmMemorySeqReadTagLocal);
      Context.FastMem->EmitCall(Function, WasmFastMemKind::ProbeWriteSpan, 0);
      Function.LocalTee(WasmMemFastPtrLocal);
      Function.I64Eqz();
      Function.IfUnlikely();
      Function.LocalGet(WasmMemFastAddrLocal);
      EmitFPRValue(Function, Context.IR, Op->ValueLow);
      EmitGuestMemoryVectorStore(Context, IR::OpSize::i128Bit);
      Function.LocalGet(WasmMemFastAddrLocal);
      Function.I64Const(16);
      Function.I64Add();
      Function.LocalGet(WasmSystemVectorLocal);
      EmitGuestMemoryVectorStore(Context, IR::OpSize::i128Bit);
      Function.Else();
      Function.LocalGet(WasmMemFastAddrLocal);
      Function.I64Const(std::bit_cast<int64_t>(~WasmMemoryPageMask));
      Function.I64And();
      Function.LocalSet(WritePageLocal);
      Function.LocalGet(WasmMemFastPtrLocal);
      Function.LocalGet(WasmMemFastAddrLocal);
      Function.I64Sub();
      Function.LocalSet(WriteDeltaLocal);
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

    Function.LocalGet(WasmScratchLocal0);
    EmitFPRValue(Function, Context.IR, Op->ValueLow);
    EmitFPRValue(Function, Context.IR, Op->ValueHigh);
    Function.LocalSet(WasmSystemVectorLocal);
    EmitGuestMemoryVectorStore(Context, IR::OpSize::i128Bit);

    Function.LocalGet(WasmScratchLocal0);
    if (Context.SystemImports && Context.SystemImports->DirectFlatGuestMemory) {
      Function.LocalGet(WasmSystemVectorLocal);
      EmitGuestMemoryVectorStore(Context, IR::OpSize::i128Bit, 16);
    } else {
      Function.I64Const(16);
      Function.I64Add();
      Function.LocalGet(WasmSystemVectorLocal);
      EmitGuestMemoryVectorStore(Context, IR::OpSize::i128Bit);
    }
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
} // namespace FEXCore::CPU::Wasm64
