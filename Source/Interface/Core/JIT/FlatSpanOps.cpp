// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "Interface/Core/Runtime/GuestMemoryCache.h"

#include <algorithm>
#include <limits>

namespace FEXCore::CPU::Wasm64 {
// A Flat32 span can cover an input stream and an independently based output
// stream. Only reuse their translations. Do not move accesses, snapshot input
// bytes or assume the two mappings are disjoint.
namespace {
  struct FlatRange {
    unsigned Base {};
    int32_t Low {};
    int32_t High {};
    unsigned Count {};

    bool Extend(unsigned Reg, int32_t Offset, int32_t Width) {
      if ((Count && Base != Reg) || Width <= 0) {
        return false;
      }
      const int64_t Off64 = Offset;
      const int64_t End64 = Off64 + static_cast<int64_t>(Width);
      const int64_t Begin = Count ? std::min<int64_t>(Low, Off64) : Off64;
      const int64_t End = Count ? std::max<int64_t>(High, End64) : End64;
      if (Begin < std::numeric_limits<int32_t>::min() || End > std::numeric_limits<int32_t>::max() ||
          (End - Begin) > static_cast<int64_t>(WasmMemoryPageSize)) {
        return false;
      }
      Base = Reg;
      Low = static_cast<int32_t>(Begin);
      High = static_cast<int32_t>(End);
      ++Count;
      return true;
    }
  };

  // The enclosing block branches to scalar fallback on any miss. A tagged
  // output must go through the normal dirty tracking path.
  void ProbeFlatRange(CodeEmitter::FunctionEmitter& Fn, const FlatRange& Range, bool Write) {
    constexpr auto ReadTable = offsetof(Core::CpuStateFrame, Pointers.ThreadStopHandlerSpillSRA);
    constexpr auto WriteTable = offsetof(Core::CpuStateFrame, Pointers.ThreadDispatchSyscallHandler);
    auto Miss = [&] { Require(Fn.BrIf(0), "Wasm64 Flat32 span miss"); };
    Fn.LocalGet(WasmFixedRegisterLocalBase + Range.Base);
    if (Range.Low) {
      Fn.I64Const(Range.Low);
      Fn.I64Add();
    }
    // Keep the high bits so a wrapping group or a 4 GiB overflow misses.
    Fn.LocalTee(WasmScratchLocal0);
    Fn.I64Const(std::bit_cast<int64_t>(UINT64_C(0xffffffff00000000) | WasmMemoryPageMask));
    Fn.I64And();
    Fn.I64Const(WasmMemoryPageSize - (Range.High - Range.Low));
    Fn.I64GtU();
    Miss();

    Fn.LocalGet(WasmStateParameter);
    Require(Fn.I64Load(Write ? WriteTable : ReadTable), "Wasm64 Flat32 span table");
    Fn.LocalTee(WasmScratchLocal1);
    Fn.I64Eqz();
    Miss();
    Fn.LocalGet(WasmScratchLocal1);
    Fn.LocalGet(WasmScratchLocal0);
    Fn.I64Const(WasmMemoryPageShift);
    Fn.I64ShrU();
    Fn.I64Const(3);
    Fn.I64Shl();
    Fn.I64Add();
    Require(Fn.I64Load(0), "Wasm64 Flat32 span host page");
    Fn.LocalTee(WasmScratchLocal1);
    Fn.I64Eqz();
    Miss();
    if (Write) {
      Fn.LocalGet(WasmScratchLocal1);
      Fn.I32WrapI64();
      Fn.I32Const(FlatWritePageTrackedBit);
      Fn.I32And();
      Miss();
    }
    Fn.LocalGet(WasmScratchLocal1);
    Fn.LocalGet(WasmScratchLocal0);
    Fn.I64Const(WasmMemoryPageMask);
    Fn.I64And();
    Fn.I64Add();
    Fn.LocalSet(Write ? WasmMemFastValLocal : WasmMemFastPtrLocal);
  }
} // namespace

void BeginFlatSpan(LoweringContext& Context, IR::Ref First) {
  const auto& IR = Context.IR;
  auto& Span = Context.Span;
  struct Address {
    int Base {-1};
    int32_t Offset {};
    bool Narrowed {};
  };
  // Initial architectural values are available at the first access.
  // A temporary only becomes usable after a proven constant addition.
  std::array<Address, WasmGPRLocalCount + 8> Values {};
  auto Binding = [&](IR::PhysicalRegister Reg) -> Address* {
    if (Reg.AsRegClass() == IR::RegClass::GPRFixed && Reg.Reg < 8) {
      return &Values[Reg.Reg];
    }
    if (Reg.AsRegClass() == IR::RegClass::GPR && Reg.Reg < WasmGPRLocalCount) {
      return &Values[8 + Reg.Reg];
    }
    return nullptr;
  };
  for (int I = 0; I < 8; ++I) {
    Values[I].Base = I;
  }
  auto Derive = [&](IR::Ref Node, Address& Dest) {
    const auto* Add = IR.GetOp<IR::IROp_Add>(Node);
    const auto* Base = Add->Src1.IsImmediate() ? Binding(IR::PhysicalRegister {Add->Src1}) : nullptr;
    if (Base && Base->Base >= 0) {
      if (const auto Delta = ReadSpanDisplacement(IR, Add->Src2)) {
        const int64_t Sum = static_cast<int64_t>(Base->Offset) + static_cast<int64_t>(*Delta);
        if (Sum < std::numeric_limits<int32_t>::min() || Sum > std::numeric_limits<int32_t>::max()) {
          return false;
        }
        Dest = {Base->Base, static_cast<int32_t>(Sum), true};
        return true;
      }
    }
    return false;
  };
  FlatRange Reads, Writes;
  uint32_t WriteMask {};
  unsigned Count {};
  auto AddField = [&](const auto* Op, bool Write, IR::OpSize Size) {
    if (Op->Class != IR::RegClass::GPR || !Op->Addr.IsImmediate() ||
        (Size != IR::OpSize::i8Bit && Size != IR::OpSize::i16Bit && Size != IR::OpSize::i32Bit)) {
      return false;
    }
    const IR::PhysicalRegister Reg {Op->Addr};
    auto* A = Binding(Reg);
    if (!A) {
      return false;
    }
    // A run can begin in the middle of an unrolled loop. Recover only
    // the immediately preceding definition of this address temporary.
    if (!Count && Reg.AsRegClass() == IR::RegClass::GPR) {
      auto Prev = IR.at(First);
      --Prev;
      if (Prev == IR.end()) {
        return false;
      }
      const auto [Node, Header] = *Prev;
      if (Header->Op != IR::OP_ADD || Header->Size != IR::OpSize::i32Bit ||
          IR::PhysicalRegister {Node} != Reg || !Derive(Node, *A)) {
        return false;
      }
    }
    if (A->Base < 0) {
      return false;
    }
    int32_t Offset = A->Offset;
    if (!Op->Offset.IsInvalid()) {
      // The memory op adds this displacement in i64. Folding it across
      // an i32 wrap could make an out-of-range access appear in bounds.
      if (A->Narrowed || Op->OffsetScale != 1 || Op->OffsetType != IR::MemOffsetType::SXTX) {
        return false;
      }
      const auto Delta = ReadSpanDisplacement(IR, Op->Offset);
      if (!Delta) {
        return false;
      }
      const int64_t Sum = static_cast<int64_t>(Offset) + static_cast<int64_t>(*Delta);
      if (Sum < std::numeric_limits<int32_t>::min() || Sum > std::numeric_limits<int32_t>::max()) {
        return false;
      }
      Offset = static_cast<int32_t>(Sum);
    }
    if (!(Write ? Writes : Reads).Extend(A->Base, Offset, static_cast<int32_t>(ScalarSize(Size)))) {
      return false;
    }
    WriteMask |= static_cast<unsigned>(Write) << Count;
    Span.Offsets[Count++] = Offset;
    return true;
  };

  // Anything capable of dropping the dispatcher's read scope ends the
  // group. A failed probe leaves all subsequent operations on the slow
  // arm, even if their helpers fill or replace a page table entry.
  auto It = IR.at(First);
  for (unsigned Step = 0; Step < 96 && It != IR.end() && Count < Span.Offsets.size(); ++Step, ++It) {
    const auto [Node, Op] = *It;
    if (Op->Op == IR::OP_GUESTOPCODE || Op->Op == IR::OP_INLINECONSTANT || Op->Op == IR::OP_INVALIDATEFLAGS) {
      continue;
    }
    if (Op->Op == IR::OP_STOREMEM || Op->Op == IR::OP_STOREMEMTSO) {
      if (!(Op->Op == IR::OP_STOREMEM ? AddField(IR.GetOp<IR::IROp_StoreMem>(Node), true, Op->Size)
                                      : AddField(IR.GetOp<IR::IROp_StoreMemTSO>(Node), true, Op->Size))) {
        break;
      }
      continue;
    }
    auto* Dest = Binding(IR::PhysicalRegister {Node});
    if (!Dest) {
      break;
    }
    if (Op->Op == IR::OP_WASMLOADMEM || Op->Op == IR::OP_WASMLOADMEMTSO) {
      if (!(Op->Op == IR::OP_WASMLOADMEM ? AddField(IR.GetOp<IR::IROp_WasmLoadMem>(Node), false, Op->Size)
                                         : AddField(IR.GetOp<IR::IROp_WasmLoadMemTSO>(Node), false, Op->Size))) {
        break;
      }
    } else if (Op->Op == IR::OP_ADD && Op->Size == IR::OpSize::i32Bit) {
      if (Derive(Node, *Dest)) {
        continue;
      }
    } else if (Op->Op != IR::OP_STOREREGISTER && Op->Op != IR::OP_CONSTANT && Op->Op != IR::OP_MUL && Op->Op != IR::OP_ROR &&
               Op->Op != IR::OP_SUB && Op->Op != IR::OP_XOR && Op->Op != IR::OP_AND && Op->Op != IR::OP_OR) {
      break;
    }
    *Dest = {};
  }
  if (Reads.Count < 3 || (Writes.Count && Writes.Count < 2)) {
    return;
  }
  for (unsigned I = 0; I < Count; ++I) {
    Span.Offsets[I] -= (WriteMask & (1u << I)) ? Writes.Low : Reads.Low;
  }
  Span.WriteMask = WriteMask;
  Span.StreamMask = WriteMask;
  Span.VectorMask = 0;
  Span.Count = Count;
  Span.Next = 0;
  auto& Fn = Context.Function;
  // Publish the read pointer last. Its zero value disables both streams.
  Fn.I64Const(0);
  Fn.LocalSet(WasmMemFastPtrLocal);
  Require(Fn.Block(), "Wasm64 Flat32 span guard");
  if (Writes.Count) {
    ProbeFlatRange(Fn, Writes, true);
  }
  ProbeFlatRange(Fn, Reads, false);
  Fn.End();
}
} // namespace FEXCore::CPU::Wasm64
