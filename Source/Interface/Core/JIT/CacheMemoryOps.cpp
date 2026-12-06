// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <array>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  void EmitCacheLineAddressCheck(LoweringContext& Context, IR::OrderedNodeWrapper Addr) {
    EmitMemoryAddress(Context.Function, Context.IR, Addr, IR::OrderedNodeWrapper {}, IR::MemOffsetType::SXTX, 1, Context.GuestEntry);
    EmitGuestMemoryLoad(Context, IR::OpSize::i8Bit);
    Context.Function.Drop();

    // Wasm exposes no cache-line writeback/invalidation instruction. The guest
    // byte load retains the address fault behavior; a full fence is a safe,
    // conservative substitute for the ordering portion of cache maintenance.
    Context.Function.AtomicFence();
  }
} // namespace

void EmitCacheLineZero(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp != nullptr, "Wasm64 cache-line zero emitter received null IR op");
  Require(IROp->Op == IR::IROps::OP_CACHELINEZERO, "Wasm64 cache-line zero emitter received unexpected IR opcode {}", IR::GetName(IROp->Op));
  const auto* Op = Context.IR.GetOp<IR::IROp_CacheLineZero>(CodeNode);
  Require(Op != nullptr, "Wasm64 cache-line zero emitter missing CacheLineZero payload");
  Require(!Op->Addr.IsInvalid(), "Wasm64 cache-line zero emitter received invalid address");

  // CLZERO clears exactly one 64-byte line. Route four 16-byte stores through
  // the guest-memory vector helper so address validation and fault delivery
  // remain consistent with other accesses.
  const std::array<uint8_t, 16> Zero {};
  Context.Function.V128Const(Zero);
  Context.Function.LocalSet(WasmMemoryVectorLocal);

  if (!Op->Addr.IsImmediate() && Context.IR.GetOp<IR::IROp_Header>(Op->Addr)->Op == IR::IROps::OP_INLINECONSTANT) {
    const uint64_t AlignedBase = Context.IR.GetOp<IR::IROp_InlineConstant>(Op->Addr)->Constant & ~uint64_t {63};
    for (uint32_t Offset = 0; Offset < 64; Offset += 16) {
      Context.Function.I64Const(static_cast<int64_t>(AlignedBase + Offset));
      Context.Function.LocalGet(WasmMemoryVectorLocal);
      EmitGuestMemoryVectorStore(Context, IR::OpSize::i128Bit);
    }
    return;
  }

  // Snapshot the address before using a scratch local, then align it down to
  // the architectural 64-byte cache-line boundary.
  EmitMemoryAddress(Context.Function, Context.IR, Op->Addr, IR::OrderedNodeWrapper {}, IR::MemOffsetType::SXTX, 1, Context.GuestEntry);
  Context.Function.I64Const(-64);
  Context.Function.I64And();
  Context.Function.LocalTee(WasmScratchLocal0);

  for (uint32_t Offset = 0; Offset < 64; Offset += 16) {
    if (Offset != 0) {
      Context.Function.LocalGet(WasmScratchLocal0);
      Context.Function.I64Const(Offset);
      Context.Function.I64Add();
    }
    Context.Function.LocalGet(WasmMemoryVectorLocal);
    EmitGuestMemoryVectorStore(Context, IR::OpSize::i128Bit);
  }
}

void EmitCacheMaintenance(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp != nullptr, "Wasm64 cache-maintenance emitter received null IR op");
  switch (IROp->Op) {
  case IR::IROps::OP_CACHELINECLEAR: {
    const auto* Op = Context.IR.GetOp<IR::IROp_CacheLineClear>(CodeNode);
    Require(Op != nullptr, "Wasm64 cache-maintenance emitter missing CacheLineClear payload");
    Require(!Op->Addr.IsInvalid(), "Wasm64 CacheLineClear received invalid address");
    // Even CLFLUSHOPT's Serialize=false case may use the stronger fence here.
    EmitCacheLineAddressCheck(Context, Op->Addr);
    return;
  }
  case IR::IROps::OP_CACHELINECLEAN: {
    const auto* Op = Context.IR.GetOp<IR::IROp_CacheLineClean>(CodeNode);
    Require(Op != nullptr, "Wasm64 cache-maintenance emitter missing CacheLineClean payload");
    Require(!Op->Addr.IsInvalid(), "Wasm64 CacheLineClean received invalid address");
    EmitCacheLineAddressCheck(Context, Op->Addr);
    return;
  }
  default: Require(false, "Wasm64 cache-maintenance emitter received unexpected IR opcode {}", IR::GetName(IROp->Op)); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
