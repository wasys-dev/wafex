// SPDX-License-Identifier: MIT

#include "IRCompiler.h"

namespace FEXCore::CPU::Wasm64 {
namespace {
void EmitNarrowAtomicStore(CodeEmitter::FunctionEmitter& Function, IR::OpSize Size) {
  Function.LocalGet(WasmScratchLocal2);
  Function.LocalGet(WasmScratchLocal1);
  switch (Size) {
  case IR::OpSize::i16Bit:
    Require(Function.I64AtomicStore16(0), "Wasm64 could not encode a TSO i16 guest memory store");
    break;
  case IR::OpSize::i32Bit:
    Require(Function.I64AtomicStore32(0), "Wasm64 could not encode a TSO i32 guest memory store");
    break;
  default: Require(false, "Wasm64 unaligned-store fallback only supports i16/i32"); break;
  }
}

void EmitWithinWordAtomicStore(CodeEmitter::FunctionEmitter& Function, IR::OpSize Size) {
  const uint64_t ValueMask = Size == IR::OpSize::i16Bit ? 0xFFFFULL : 0xFFFF'FFFFULL;

  // Keep the original address so each retry can recover the aligned word and
  // the byte position. The input value is already in ScratchLocal1.
  Function.LocalGet(WasmScratchLocal2);
  Function.I64Const(-8);
  Function.I64And();
  Require(Function.I64AtomicLoad(0), "Wasm64 could not encode the aligned word load for an unaligned TSO store");
  Function.LocalSet(WasmArithmeticResultLocal);

  Function.Loop();

  // compare_exchange stack order is aligned address, expected word, replacement word.
  Function.LocalGet(WasmScratchLocal2);
  Function.I64Const(-8);
  Function.I64And();
  Function.LocalGet(WasmArithmeticResultLocal);

  // Preserve every byte outside the guest store's range.
  Function.LocalGet(WasmArithmeticResultLocal);
  Function.I64Const(static_cast<int64_t>(ValueMask));
  Function.LocalGet(WasmScratchLocal2);
  Function.I64Const(7);
  Function.I64And();
  Function.I64Const(3);
  Function.I64Shl();
  Function.I64Shl();
  Function.I64Const(-1);
  Function.I64Xor();
  Function.I64And();

  // Insert the low 16 or 32 bits of the value at the original byte offset.
  Function.LocalGet(WasmScratchLocal1);
  Function.I64Const(static_cast<int64_t>(ValueMask));
  Function.I64And();
  Function.LocalGet(WasmScratchLocal2);
  Function.I64Const(7);
  Function.I64And();
  Function.I64Const(3);
  Function.I64Shl();
  Function.I64Shl();
  Function.I64Or();

  Require(Function.I64AtomicRmwCmpxchg(0), "Wasm64 could not encode the aligned word compare-exchange for an unaligned TSO store");
  Function.LocalTee(WasmScratchLocal0);

  // On contention, cmpxchg returns the actual word. Recompute the replacement
  // from that value and retry so updates to neighboring bytes are retained.
  Function.LocalGet(WasmArithmeticResultLocal);
  Function.I64Ne();
  Function.If();
  Function.LocalGet(WasmScratchLocal0);
  Function.LocalSet(WasmArithmeticResultLocal);
  Require(Function.Br(1), "Wasm64 unaligned TSO store has an invalid compare-exchange retry target");
  Function.End();

  Function.End();
}
} // namespace

// The incoming operand stack contains the memory64 address followed by the
// i64 store value. Naturally aligned and cross-word accesses keep the existing
// narrow atomic store behavior; only a misaligned store contained in one i64
// word uses a compare-exchange loop to preserve adjacent bytes.
void EmitTSOScalarStore(LoweringContext& Context, IR::OpSize Size) {
  Require(Size == IR::OpSize::i16Bit || Size == IR::OpSize::i32Bit, "Wasm64 unaligned TSO scalar store only supports i16/i32");

  // Snapshot before any branch so address/value aliasing and local writes do
  // not change either incoming operand.
  Context.Function.LocalSet(WasmScratchLocal1);
  Context.Function.LocalSet(WasmScratchLocal2);

  const uint32_t SizeBytes = Size == IR::OpSize::i16Bit ? 2 : 4;

  // An unaligned store can be updated as one aligned i64 CAS only if all its
  // bytes are inside the same aligned word. Naturally aligned and cross-word
  // stores retain the original narrow atomic path.
  Context.Function.LocalGet(WasmScratchLocal2);
  Context.Function.I64Const(SizeBytes - 1);
  Context.Function.I64And();
  Context.Function.I32WrapI64();
  Context.Function.LocalGet(WasmScratchLocal2);
  Context.Function.I64Const(7);
  Context.Function.I64And();
  Context.Function.I64Const(8 - SizeBytes);
  Context.Function.I64LeU();
  Context.Function.I32And();
  Context.Function.If();
  EmitWithinWordAtomicStore(Context.Function, Size);
  Context.Function.Else();
  EmitNarrowAtomicStore(Context.Function, Size);
  Context.Function.End();
}

} // namespace FEXCore::CPU::Wasm64
