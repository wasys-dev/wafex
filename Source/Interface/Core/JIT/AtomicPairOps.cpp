// SPDX-License-Identifier: MIT

#include "IRCompiler.h"

#include <array>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr uint64_t PairHalfMask = 0xFFFF'FFFFULL;

  void EmitPairValue(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Lo, IR::OrderedNodeWrapper Hi,
                     uint64_t GuestEntry) {
    // The i32 CASPair form atomically compares two adjacent little-endian words.
    EmitValue(Function, IR, Hi, GuestEntry);
    Function.I64Const(static_cast<int64_t>(PairHalfMask));
    Function.I64And();
    Function.I64Const(32);
    Function.I64Shl();

    EmitValue(Function, IR, Lo, GuestEntry);
    Function.I64Const(static_cast<int64_t>(PairHalfMask));
    Function.I64And();
    Function.I64Or();
  }

  void EmitPairVectorValue(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Lo,
                           IR::OrderedNodeWrapper Hi, uint64_t GuestEntry) {
    Function.V128Const(std::array<uint8_t, 16> {});
    EmitValue(Function, IR, Lo, GuestEntry);
    Require(Function.I64x2ReplaceLane(0), "Wasm64 could not encode low CASPair i64 lane");
    EmitValue(Function, IR, Hi, GuestEntry);
    Require(Function.I64x2ReplaceLane(1), "Wasm64 could not encode high CASPair i64 lane");
  }
} // namespace

void EmitAtomicPair(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp->Op == IR::IROps::OP_CASPAIR, "Wasm64 atomic pair emitter received non-CASPair IR");
  Require(IROp->Size == IROp->ElementSize, "Wasm64 CASPair size and element size differ");
  Require(IROp->Size == IR::OpSize::i32Bit || IROp->Size == IR::OpSize::i64Bit, "Wasm64 CASPair supports only 32-bit or 64-bit halves");

  const auto* Pair = Context.IR.GetOp<IR::IROp_CASPair>(CodeNode);
  auto& Function = Context.Function;
  EmitMemoryAddress(Function, Context.IR, Pair->Addr, IR::OrderedNodeWrapper {}, IR::MemOffsetType::SXTX, 1, Context.GuestEntry);

  if (IROp->Size == IR::OpSize::i32Bit) {
    // The scalar helper handles a single 64-bit atomic transaction. Snapshot
    // desired before publishing either expected half to its output local. The
    // fault path must retain the full pre-instruction RDX:RAX values; only the
    // values passed to the helper are narrowed to 32-bit halves.
    EmitPairValue(Function, Context.IR, Pair->DesiredLo, Pair->DesiredHi, Context.GuestEntry);
    EmitValue(Function, Context.IR, Pair->ExpectedHi, Context.GuestEntry);
    Function.LocalTee(LocalForRegister(IR::PhysicalRegister(Pair->OutHi)));
    Function.I64Const(static_cast<int64_t>(PairHalfMask));
    Function.I64And();
    Function.I64Const(32);
    Function.I64Shl();
    EmitValue(Function, Context.IR, Pair->ExpectedLo, Context.GuestEntry);
    Function.LocalTee(LocalForRegister(IR::PhysicalRegister(Pair->OutLo)));
    Function.I64Const(static_cast<int64_t>(PairHalfMask));
    Function.I64And();
    Function.I64Or();
    EmitGuestMemoryAtomic(Context, IR::OpSize::i64Bit, WasmGuestAtomicOperation::CompareExchange);
    Function.LocalSet(WasmMemoryResultLocal);

    // Stage both old halves on the operand stack before publishing either
    // output, preserving post-RA aliases with the input registers.
    Function.LocalGet(WasmMemoryResultLocal);
    Function.I64Const(32);
    Function.I64ShrU();
    Function.I64Const(static_cast<int64_t>(PairHalfMask));
    Function.I64And();
    Function.LocalGet(WasmMemoryResultLocal);
    Function.I64Const(static_cast<int64_t>(PairHalfMask));
    Function.I64And();
    Function.LocalSet(LocalForRegister(IR::PhysicalRegister(Pair->OutLo)));
    Function.LocalSet(LocalForRegister(IR::PhysicalRegister(Pair->OutHi)));
    return;
  }

  // The 128-bit helper applies the process-wide guest-memory lock and owns
  // alignment/fault handling. Stage desired first so publishing the expected
  // RDX:RAX pair cannot clobber an aliased input. Its stack ABI is
  // [address, expected, desired].
  EmitPairVectorValue(Function, Context.IR, Pair->DesiredLo, Pair->DesiredHi, Context.GuestEntry);
  Function.LocalSet(WasmSecondaryVectorLocal);
  EmitPairVectorValue(Function, Context.IR, Pair->ExpectedLo, Pair->ExpectedHi, Context.GuestEntry);
  Function.LocalTee(WasmMemoryVectorLocal);
  Function.LocalGet(WasmMemoryVectorLocal);
  Require(Function.I64x2ExtractLane(0), "Wasm64 could not extract low expected CASPair i64 lane");
  Function.LocalSet(LocalForRegister(IR::PhysicalRegister(Pair->OutLo)));
  Function.LocalGet(WasmMemoryVectorLocal);
  Require(Function.I64x2ExtractLane(1), "Wasm64 could not extract high expected CASPair i64 lane");
  Function.LocalSet(LocalForRegister(IR::PhysicalRegister(Pair->OutHi)));
  Function.LocalGet(WasmSecondaryVectorLocal);
  EmitGuestMemoryCAS128(Context);
  Function.LocalTee(WasmMemoryVectorLocal);
  Require(Function.I64x2ExtractLane(1), "Wasm64 could not extract high CASPair i64 result");
  Function.LocalGet(WasmMemoryVectorLocal);
  Require(Function.I64x2ExtractLane(0), "Wasm64 could not extract low CASPair i64 result");
  Function.LocalSet(LocalForRegister(IR::PhysicalRegister(Pair->OutLo)));
  Function.LocalSet(LocalForRegister(IR::PhysicalRegister(Pair->OutHi)));
}

} // namespace FEXCore::CPU::Wasm64
