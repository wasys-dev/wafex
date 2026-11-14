// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  void EmitCacheLineAddressCheck(LoweringContext& Context, IR::OrderedNodeWrapper Addr) {
    auto& Function = Context.Function;
    EmitMemoryAddress(Function, Context.IR, Addr, IR::OrderedNodeWrapper {}, IR::MemOffsetType::SXTX, 1, Context.GuestEntry);
    EmitGuestMemoryLoad(Context, IR::OpSize::i8Bit);
    Function.Drop();

    // Wasm exposes no cache-line writeback/invalidation instruction. The guest
    // byte load retains the address fault behavior; a full fence is a safe,
    // conservative substitute for the ordering portion of cache maintenance.
    Function.AtomicFence();
  }
} // namespace

void EmitCacheLineZero(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp->Op == IR::IROps::OP_CACHELINEZERO, "Wasm64 cache-line zero emitter received unexpected IR opcode {}", IR::GetName(IROp->Op));
  const auto* Op = Context.IR.GetOp<IR::IROp_CacheLineZero>(CodeNode);

  auto& Function = Context.Function;
  // Snapshot the address before using a scratch local, then align it down to
  // the architectural 64-byte cache-line boundary.
  EmitMemoryAddress(Function, Context.IR, Op->Addr, IR::OrderedNodeWrapper {}, IR::MemOffsetType::SXTX, 1, Context.GuestEntry);
  Function.I64Const(-64);
  Function.I64And();
  Function.LocalSet(WasmScratchLocal0);

  // CLZERO clears exactly one 64-byte line. Route every scalar store through
  // the guest-memory helper so address validation and guest-fault delivery
  // remain consistent with other accesses.
  for (uint32_t Offset = 0; Offset < 64; Offset += sizeof(uint64_t)) {
    Function.LocalGet(WasmScratchLocal0);
    if (Offset != 0) {
      Function.I64Const(Offset);
      Function.I64Add();
    }
    Function.I64Const(0);
    EmitGuestMemoryStore(Context, IR::OpSize::i64Bit);
  }
}

void EmitCacheMaintenance(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_CACHELINECLEAR: {
    const auto* Op = Context.IR.GetOp<IR::IROp_CacheLineClear>(CodeNode);
    // Even CLFLUSHOPT's Serialize=false case may use the stronger fence here.
    EmitCacheLineAddressCheck(Context, Op->Addr);
    return;
  }
  case IR::IROps::OP_CACHELINECLEAN: {
    const auto* Op = Context.IR.GetOp<IR::IROp_CacheLineClean>(CodeNode);
    EmitCacheLineAddressCheck(Context, Op->Addr);
    return;
  }
  default: Require(false, "Wasm64 cache-maintenance emitter received unexpected IR opcode {}", IR::GetName(IROp->Op)); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
