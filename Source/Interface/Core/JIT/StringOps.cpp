// SPDX-License-Identifier: MIT

#include "IRCompiler.h"
#include <bit>
#include <optional>
#if defined(WAFEX_SNAPSHOT_COMPILER)
#include "Snapshot.h"
#include "Runtime/SnapshotFrame.h"
#endif

#include <cstddef>

namespace FEXCore::CPU::Wasm64 {
namespace {

  uint32_t StringOutputLocal(const IR::IRListView& IR, IR::OrderedNodeWrapper Output, const char* Description) {
    Require(!Output.IsInvalid(), "Wasm64 string memory has an invalid {} output", Description);
    const IR::PhysicalRegister Register = Output.IsImmediate() ? IR::PhysicalRegister(Output) : IR::PhysicalRegister(IR.GetNode(Output));
    Require(Register.AsRegClass() == IR::RegClass::GPR || Register.AsRegClass() == IR::RegClass::GPRFixed,
            "Wasm64 string memory {} output is not a GPR", Description);
    return LocalForRegister(Register);
  }

  void EmitStringStride(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Direction,
                        uint32_t ElementSize, uint64_t GuestEntry, uint32_t DestinationLocal) {
    // The frontend encodes the direction as the raw DF byte: 0 (reset or
    // DF=0 without an explicit CLD), +1 after CLD, -1 after STD. Forward is
    // anything not negative; matching upstream's `tbnz Direction, #1` would
    // otherwise send the initial DF=0 state to the backward loop.
    Function.I64Const(ElementSize);
    Function.I64Const(-static_cast<int64_t>(ElementSize));
    EmitValue(Function, IR, Direction, GuestEntry);
    Function.I64Const(0);
    Function.I64GeS();
    Function.Select();
    Function.LocalSet(DestinationLocal);
  }

  void EmitLoopBodyStart(CodeEmitter::FunctionEmitter& Function, uint32_t CountLocal) {
    Function.Loop();
    Function.LocalGet(CountLocal);
    Function.I64Eqz();
    Function.I32Eqz();
    Function.If();
  }

  void EmitLoopBodyEnd(LoweringContext& Context, uint32_t CountLocal, void (*EmitProgress)(LoweringContext&)) {
    auto& Function = Context.Function;
    Function.LocalGet(CountLocal);
    Function.I64Const(1);
    Function.I64Sub();
    Function.LocalTee(CountLocal);

    // With single-stepping inactive, return to the dispatcher within 1024
    // completed elements. The caller has advanced the address to the next
    // element. A zero count completes through the normal IR path.
    Function.I64Const(1024 - 1);
    Function.I64And();
    Function.I64Eqz();
    Function.If();
    Function.LocalGet(CountLocal);
    Function.I64Eqz();
    Function.I32Eqz();
    // Packed TF may owe a trap for this instruction. A synthetic same-RIP
    // entry would consume it before the existing single-step path can finish.
    constexpr uint32_t TrapFlagOffset = offsetof(FEXCore::Core::CpuStateFrame, State.flags[FEXCore::X86State::RFLAG_TF_RAW_LOC]);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load8U(TrapFlagOffset), "Wasm64 could not load the packed TF state at the REP polling boundary");
    Function.I64Eqz();
    Function.I32And();
    Function.If();
    if (Context.PendingCarryInvert) {
      // Normalize lazy CF on the returning preemption edge without mutating the loop.
      Function.LocalGet(WasmNZCVLocal);
      Function.I32Const(1 << 29);
      Function.I32Xor();
      Function.LocalSet(WasmNZCVLocal);
    }
    EmitMaterializeGuestRegisters(Function, Context.UsedRegisters);
    EmitProgress(Context);
    if (Context.HasDeferredSyscallR11) {
      // Run AFTER EmitProgress because EmitFlushDeferredSyscallR11 clobbers
      // WasmScratchLocal0 when FastMem == nullptr, and writes R11 to Frame.
      EmitFlushDeferredSyscallR11(Function, Context.FastMem);
    }
    if (Context.HasLocalBudget) {
      EmitFlushLocalBudget(Function);
    }
    EmitPublishGuestRIP(Function);
    Function.I64Const(static_cast<int64_t>(WasmExitReason::Continue));
    Function.Return();
    Function.End();
    Function.End();

    Require(Function.Br(1), "Wasm64 could not encode a string memory loop branch");
    Function.End();
    Function.End();
  }

  void EmitStoreDirectionFlagFromStride(CodeEmitter::FunctionEmitter& Function) {
    // STD/CLD stay in the frontend register cache across REP instructions, so
    // `std; rep movs; cld` may never have flushed DF=-1 to Frame->State before
    // a cooperative preemption or fault exit at the REP instruction RIP.
    // Materialize the active DF byte (+1 or -1) from WasmArithmeticResultLocal
    // so resuming at CurrentGuestRIP continues in the same direction.
    constexpr uint32_t DFOffset = offsetof(FEXCore::Core::CpuStateFrame, State.flags[FEXCore::X86State::RFLAG_DF_RAW_LOC]);
    Function.LocalGet(WasmStateParameter);
    Function.I32Const(1);
    Function.I32Const(0xFF);
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I64Const(0);
    Function.I64GtS();
    Function.Select();
    Require(Function.I32Store8(DFOffset), "Wasm64 could not store pending REP direction flag");
  }

  template<bool HasPrefix>
  void EmitRepStosProgress(LoweringContext& Context) {
    auto& Function = Context.Function;
    // The loop advances these locals only after a successful store. They
    // identify the next element to execute when resuming at REP STOS.
    constexpr uint32_t CountOffset = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[FEXCore::X86State::REG_RCX]);
    constexpr uint32_t DestinationOffset = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[FEXCore::X86State::REG_RDI]);
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmScratchLocal1);
    Require(Function.I64Store(CountOffset), "Wasm64 could not store the remaining REP STOS count");

    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmScratchLocal0);
    if constexpr (HasPrefix) {
      Function.LocalGet(WasmMemoryResultLocal);
      Function.I64Sub();
    }
    // H2-w383: Match EmitRepMovsProgress:153 — wrap 32-bit guest RDI/EDI
    // on DF=0/DF=1 crossing 0/0xffffffff or with a segment Prefix.
    NormalizeIntegerTop(Function, Context.GuestAddressSize);
    Require(Function.I64Store(DestinationOffset), "Wasm64 could not store the pending REP STOS destination");
    EmitStoreDirectionFlagFromStride(Function);
  }

  void EmitRepMovsProgress(LoweringContext& Context) {
    auto& Function = Context.Function;
    constexpr auto Count = FEXCore::X86State::REG_RCX;
    constexpr uint32_t GPROffset = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[0]);

    // The frontend flushes its register cache before each guest instruction.
    // The fixed locals still hold its original architectural offsets, whereas
    // the loop's moving addresses already include the source/dest segments.
    Function.LocalGet(WasmFixedRegisterLocalBase + Count);
    NormalizeIntegerTop(Function, Context.GuestAddressSize);
    Function.LocalGet(WasmScratchLocal2);
    Function.I64Sub();
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I64Mul();
    Function.LocalSet(WasmMemoryResultLocal);

    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmScratchLocal2);
    Require(Function.I64Store(GPROffset + Count * sizeof(uint64_t)), "Wasm64 could not store the remaining REP MOVS count");

    // Store completion is the iteration's commit point. A fault at either
    // the load or the store leaves the same element pending for retry.
    for (const auto Register : {FEXCore::X86State::REG_RSI, FEXCore::X86State::REG_RDI}) {
      Function.LocalGet(WasmStateParameter);
      Function.LocalGet(WasmFixedRegisterLocalBase + Register);
      Function.LocalGet(WasmMemoryResultLocal);
      Function.I64Add();
      // The frontend rejects address-size overrides. Compat offsets wrap at
      // 32 bits and are zero-extended in the materialized guest frame.
      NormalizeIntegerTop(Function, Context.GuestAddressSize);
      Require(Function.I64Store(GPROffset + Register * sizeof(uint64_t)), "Wasm64 could not store a pending REP MOVS offset");
    }
    EmitStoreDirectionFlagFromStride(Function);
  }

  void EmitRepAddress32(LoweringContext& Context, uint32_t OffsetLocal, IR::OrderedNodeWrapper Prefix) {
    auto& Function = Context.Function;
    Function.LocalGet(OffsetLocal);
    if (!Prefix.IsInvalid()) {
      EmitValue(Function, Context.IR, Prefix, Context.GuestEntry);
      Function.I64Add();
    }
  }

  void AdvanceRepOffset32(CodeEmitter::FunctionEmitter& Function, uint32_t OffsetLocal) {
    Function.LocalGet(OffsetLocal);
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I64Add();
    NormalizeIntegerTop(Function, IR::OpSize::i32Bit);
    Function.LocalSet(OffsetLocal);
  }

  template<bool IsMovs>
  void EmitRepProgress32(LoweringContext& Context) {
    auto& Function = Context.Function;
    constexpr uint32_t GPROffset = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[0]);
    const auto StorePending = [&](uint32_t Register, uint32_t Local) {
      Function.LocalGet(WasmStateParameter);
      Function.LocalGet(Local);
      Require(Function.I64Store(GPROffset + Register * sizeof(uint64_t)), "Wasm64 could not store pending addr32 REP progress");
    };

    // These locals are the next uncommitted element's raw, zero-extended
    // offsets and count. STOS has no source index to materialize.
    StorePending(FEXCore::X86State::REG_RCX, IsMovs ? WasmScratchLocal2 : WasmScratchLocal1);
    StorePending(FEXCore::X86State::REG_RDI, WasmScratchLocal0);
    if constexpr (IsMovs) {
      StorePending(FEXCore::X86State::REG_RSI, WasmScratchLocal1);
    }
    EmitStoreDirectionFlagFromStride(Function);
  }

  // H2-w379: Strength-reduce ElementSize scaling (1 -> no-op, 2/4/8 -> i64.shl).
  void EmitScaleByElementSize(CodeEmitter::FunctionEmitter& Function, uint32_t ElementSize) {
    if (ElementSize == 1) {
      return;
    }
    if (std::has_single_bit(ElementSize)) {
      Function.I64Const(std::countr_zero(ElementSize));
      Function.I64Shl();
      return;
    }
    Function.I64Const(static_cast<int64_t>(ElementSize));
    Function.I64Mul();
  }

  // H2-w379: Hoist Count >= 4 once outside DF=0/DF=1 dispatch so short strings
  // (Count < 4) skip both direction checks and DF=1 reuses !(Stride > 0).
  void EmitBulkCountCheck(CodeEmitter::FunctionEmitter& Function, uint32_t CountLocal,
                          bool IsAddr32, uint32_t DstLocal, std::optional<uint32_t> SrcLocal = {}) {
    Function.LocalGet(CountLocal);
    Function.I64Const(4);
    Function.I64GeU();
    if (IsAddr32) {
      // Only the addr32 IR carries raw offsets separate from segment bases.
      // The bulk import walks linear addresses. If the final element would
      // cross an index wrap, use the existing per-element offset loop instead.
      // Counts are u32 and stride is +/-1,2,4,8, so the signed displacement
      // fits in i64. Unsigned comparison rejects underflow as well as overflow.
      auto CheckOffset = [&](uint32_t Offset) {
        Function.LocalGet(Offset);
        Function.LocalGet(CountLocal);
        Function.I64Const(1);
        Function.I64Sub();
        Function.LocalGet(WasmArithmeticResultLocal);
        Function.I64Mul();
        Function.I64Add();
        Function.I64Const(0xffffffffLL);
        Function.I64LeU();
        Function.I32And();
      };
      CheckOffset(DstLocal);
      if (SrcLocal) CheckOffset(*SrcLocal);
    }
    Function.If();
  }

  void EmitBulkForwardIf(CodeEmitter::FunctionEmitter& Function) {
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I64Const(0);
    Function.I64GtS();
    Function.If();
  }

  void EmitBulkSnapshotLocation(LoweringContext& Context) {
#if defined(WAFEX_SNAPSHOT_COMPILER)
    if (!memory_snapshot()) return;
    auto& Function = Context.Function;
    Function.LocalGet(WasmStateParameter);
    Function.I64ConstPcRel(Context.CurrentGuestRIP, Context.GuestEntry);
    Require(Function.I64Store(SnapshotAccessPC), "snapshot bulk access PC");
    Function.LocalGet(WasmStateParameter);
    const uint32_t BulkCompleted =
      Context.ExactInsnBudgetMode ? Context.CurrentBlockCompletedInsns : snapshot_prefix(Context.CurrentGuestRIP);
    Function.I64Const(BulkCompleted);
    Require(Function.I64Store(SnapshotCompleted), "snapshot bulk prefix");
#else
    (void)Context;
#endif
  }

  void EmitBulkSetFastPath(LoweringContext& Context, uint32_t DstLocal, IR::OrderedNodeWrapper Prefix, bool IsAddr32,
                           uint32_t CountLocal, uint32_t ValLocal, uint32_t ElementSize,
                           GuestMemoryFaultEmitter EmitProgress, bool HasPrefix = false) {
    if (!Context.SystemImports || !Context.SystemImports->MemoryBulkSet) {
      return;
    }
    auto& Function = Context.Function;
    EmitBulkCountCheck(Function, CountLocal, IsAddr32, DstLocal);
    // H2-w399: For !IsAddr32 both DF=0 and DF=1 execute MemoryBulkSet; hoist shared
    // snapshot location before branch and fault check after If/Else (cuts duplicate cold arm).
    if (!IsAddr32) {
      EmitBulkSnapshotLocation(Context);
    }
    EmitBulkForwardIf(Function);
    if (IsAddr32) {
      EmitBulkSnapshotLocation(Context);
      EmitRepAddress32(Context, DstLocal, Prefix);
    } else {
      Function.LocalGet(DstLocal);
    }
    Function.LocalGet(ValLocal);
    Function.LocalGet(CountLocal);
    Function.I32Const(static_cast<int32_t>(ElementSize));
    Function.LocalGet(WasmStateParameter);
    Context.CallImport(*Context.SystemImports->MemoryBulkSet);
    Function.LocalSet(WasmMemFastAddrLocal); // NewRemaining

    Function.LocalGet(CountLocal);
    Function.LocalGet(WasmMemFastAddrLocal);
    Function.I64Sub();
    EmitScaleByElementSize(Function, ElementSize);
    Function.LocalGet(DstLocal);
    Function.I64Add();
    // H2-w397 / Z3-w314: Keep 32-bit compat EDI zero-extended on bulk DF=0 wrap,
    // but do NOT truncate prefixed Addr + Prefix (matches scalar loop; normalized on exit).
    if (IsAddr32 || !HasPrefix) {
      NormalizeIntegerTop(Function, IsAddr32 ? IR::OpSize::i32Bit : Context.GuestAddressSize);
    }
    Function.LocalSet(DstLocal);

    if (IsAddr32) {
      Function.LocalGet(WasmMemFastAddrLocal);
      Function.LocalSet(CountLocal);
      EmitGuestMemoryFaultCheck(Context, true, EmitProgress);
    } else {
      // C3-w119 / H2-w379: Stride is +-ElementSize (nonzero), so Else implies DF=1 & Count >= 4.
      Function.Else();
      Function.LocalGet(DstLocal);
      Function.LocalGet(ValLocal);
      Function.LocalGet(CountLocal);
      Function.I32Const(static_cast<int32_t>(ElementSize | 0x80000000u));
      Function.LocalGet(WasmStateParameter);
      Context.CallImport(*Context.SystemImports->MemoryBulkSet);
      Function.LocalSet(WasmMemFastAddrLocal); // NewRemaining

      Function.LocalGet(DstLocal);
      Function.LocalGet(CountLocal);
      Function.LocalGet(WasmMemFastAddrLocal);
      Function.I64Sub();
      EmitScaleByElementSize(Function, ElementSize);
      Function.I64Sub();
      // H2-w397 / Z3-w314: Keep 32-bit compat EDI zero-extended on bulk DF=1 underflow wrap,
      // but do NOT truncate prefixed Addr + Prefix (matches scalar loop; normalized on exit).
      if (!HasPrefix) {
        NormalizeIntegerTop(Function, Context.GuestAddressSize);
      }
      Function.LocalSet(DstLocal);
    }
    Function.End();
    if (!IsAddr32) {
      Function.LocalGet(WasmMemFastAddrLocal);
      Function.LocalSet(CountLocal);
      EmitGuestMemoryFaultCheck(Context, true, EmitProgress);
    }
    Function.End();
  }

  void EmitBulkCopyFastPath(LoweringContext& Context, uint32_t DstLocal, IR::OrderedNodeWrapper DstPrefix,
                            uint32_t SrcLocal, IR::OrderedNodeWrapper SrcPrefix, bool IsAddr32,
                            uint32_t CountLocal, uint32_t ElementSize, GuestMemoryFaultEmitter EmitProgress) {
    if (!Context.SystemImports || !Context.SystemImports->MemoryBulkCopy) {
      return;
    }
    auto& Function = Context.Function;
    EmitBulkCountCheck(Function, CountLocal, IsAddr32, DstLocal, SrcLocal);
    // H2-w399: For !IsAddr32 both DF=0 and DF=1 execute MemoryBulkCopy; hoist shared
    // snapshot location before branch and fault check after If/Else (cuts duplicate cold arm).
    if (!IsAddr32) {
      EmitBulkSnapshotLocation(Context);
    }
    EmitBulkForwardIf(Function);
    if (IsAddr32) {
      EmitBulkSnapshotLocation(Context);
      EmitRepAddress32(Context, DstLocal, DstPrefix);
      EmitRepAddress32(Context, SrcLocal, SrcPrefix);
    } else {
      Function.LocalGet(DstLocal);
      Function.LocalGet(SrcLocal);
    }
    Function.LocalGet(CountLocal);
    Function.I32Const(static_cast<int32_t>(ElementSize));
    Function.LocalGet(WasmStateParameter);
    Context.CallImport(*Context.SystemImports->MemoryBulkCopy);
    Function.LocalSet(WasmMemFastAddrLocal); // NewRemaining

    Function.LocalGet(CountLocal);
    Function.LocalGet(WasmMemFastAddrLocal);
    Function.I64Sub();
    EmitScaleByElementSize(Function, ElementSize);
    Function.LocalSet(WasmMemFastValLocal); // CompletedBytes

    for (const uint32_t PtrLocal : {DstLocal, SrcLocal}) {
      Function.LocalGet(PtrLocal);
      Function.LocalGet(WasmMemFastValLocal);
      Function.I64Add();
      // H2-w397: Keep 32-bit compat EDI/ESI zero-extended on bulk DF=0 wrap (no-op on i64Bit).
      NormalizeIntegerTop(Function, IsAddr32 ? IR::OpSize::i32Bit : Context.GuestAddressSize);
      Function.LocalSet(PtrLocal);
    }

    if (IsAddr32) {
      Function.LocalGet(WasmMemFastAddrLocal);
      Function.LocalSet(CountLocal);
      EmitGuestMemoryFaultCheck(Context, true, EmitProgress);
    } else {
      // C3-w118 / H3-w217 / H2-w379: Stride is +-ElementSize (nonzero), so Else implies DF=1 & Count >= 4.
      Function.Else();
      Function.LocalGet(DstLocal);
      Function.LocalGet(SrcLocal);
      Function.LocalGet(CountLocal);
      Function.I32Const(static_cast<int32_t>(ElementSize | 0x80000000u));
      Function.LocalGet(WasmStateParameter);
      Context.CallImport(*Context.SystemImports->MemoryBulkCopy);
      Function.LocalSet(WasmMemFastAddrLocal); // NewRemaining

      Function.LocalGet(CountLocal);
      Function.LocalGet(WasmMemFastAddrLocal);
      Function.I64Sub();
      EmitScaleByElementSize(Function, ElementSize);
      Function.LocalSet(WasmMemFastValLocal); // CompletedBytes

      for (const uint32_t PtrLocal : {DstLocal, SrcLocal}) {
        Function.LocalGet(PtrLocal);
        Function.LocalGet(WasmMemFastValLocal);
        Function.I64Sub();
        // H2-w397: Keep 32-bit compat EDI/ESI zero-extended on bulk DF=1 underflow wrap (no-op on i64Bit).
        NormalizeIntegerTop(Function, Context.GuestAddressSize);
        Function.LocalSet(PtrLocal);
      }
    }
    Function.End();
    if (!IsAddr32) {
      Function.LocalGet(WasmMemFastAddrLocal);
      Function.LocalSet(CountLocal);
      EmitGuestMemoryFaultCheck(Context, true, EmitProgress);
    }
    Function.End();
  }

} // namespace

void LoweringContext::Op_StringMemory(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp != nullptr, "Wasm64 string memory lowering received null IR op");
  switch (IROp->Op) {
  case IR::IROps::OP_MEMSET: {
    const auto* Set = IR.GetOp<IR::IROp_MemSet>(CodeNode);
    Require(Set != nullptr, "Wasm64 MemSet lowering missing payload");
    const uint32_t ElementSize = ScalarSize(Set->Size);
    const uint32_t ResultLocal = LocalForRegister(IR::PhysicalRegister(CodeNode));

    // Keep the advancing (possibly prefixed) pointer, remaining element count,
    // fill value and signed stride in the four non-control-flow scratch locals.
    EmitValue(Function, IR, Set->Addr, GuestEntry);
    Function.LocalSet(WasmScratchLocal0);
    const bool HasPrefix = !Set->Prefix.IsInvalid();
    if (HasPrefix) {
      // Scalar stores preserve this temporary, so both exits can recover the
      // original destination offset without consulting the segment again.
      Function.LocalGet(WasmScratchLocal0);
      EmitValue(Function, IR, Set->Prefix, GuestEntry);
      Function.LocalTee(WasmMemoryResultLocal);
      Function.I64Add();
      Function.LocalSet(WasmScratchLocal0);
    }
    EmitValue(Function, IR, Set->Length, GuestEntry);
    NormalizeIntegerTop(Function, GuestAddressSize);
    Function.LocalSet(WasmScratchLocal1);
    EmitValue(Function, IR, Set->Value, GuestEntry);
    Function.LocalSet(WasmScratchLocal2);
    EmitStringStride(Function, IR, Set->Direction, ElementSize, GuestEntry, WasmArithmeticResultLocal);

    const auto EmitProgress = HasPrefix ? EmitRepStosProgress<true> : EmitRepStosProgress<false>;
    EmitBulkSetFastPath(*this, WasmScratchLocal0, IR::OrderedNodeWrapper{}, false, WasmScratchLocal1,
                        WasmScratchLocal2, ElementSize, EmitProgress, HasPrefix);

    EmitLoopBodyStart(Function, WasmScratchLocal1);
    Function.LocalGet(WasmScratchLocal0);
    Function.LocalGet(WasmScratchLocal2);
    EmitGuestMemoryStore(*this, Set->Size, EmitProgress);

    Function.LocalGet(WasmScratchLocal0);
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I64Add();
    Function.LocalSet(WasmScratchLocal0);
    EmitLoopBodyEnd(*this, WasmScratchLocal1, EmitProgress);

    // The IR result excludes Prefix, even though stores use Addr + Prefix.
    Function.LocalGet(WasmScratchLocal0);
    if (HasPrefix) {
      Function.LocalGet(WasmMemoryResultLocal);
      Function.I64Sub();
    }
    // H2-w383: Keep completed 32-bit guest RDI/EDI zero-extended.
    NormalizeIntegerTop(Function, GuestAddressSize);
    Function.LocalSet(ResultLocal);
    return;
  }
  case IR::IROps::OP_MEMCPY: {
    const auto* Copy = IR.GetOp<IR::IROp_MemCpy>(CodeNode);
    Require(Copy != nullptr, "Wasm64 MemCpy lowering missing payload");
    const uint32_t ElementSize = ScalarSize(Copy->Size);
    const uint32_t DstOutputLocal = StringOutputLocal(IR, Copy->OutDstAddress, "memcpy destination address");
    const uint32_t SrcOutputLocal = StringOutputLocal(IR, Copy->OutSrcAddress, "memcpy source address");
    Require(DstOutputLocal != SrcOutputLocal, "Wasm64 memcpy destination and source outputs alias");

    EmitValue(Function, IR, Copy->Dest, GuestEntry);
    Function.LocalSet(WasmScratchLocal0);
    EmitValue(Function, IR, Copy->Src, GuestEntry);
    Function.LocalSet(WasmScratchLocal1);
    EmitValue(Function, IR, Copy->Length, GuestEntry);
    NormalizeIntegerTop(Function, GuestAddressSize);
    Function.LocalSet(WasmScratchLocal2);
    EmitStringStride(Function, IR, Copy->Direction, ElementSize, GuestEntry, WasmArithmeticResultLocal);

    EmitBulkCopyFastPath(*this, WasmScratchLocal0, IR::OrderedNodeWrapper{}, WasmScratchLocal1,
                         IR::OrderedNodeWrapper{}, false, WasmScratchLocal2, ElementSize, EmitRepMovsProgress);

    EmitLoopBodyStart(Function, WasmScratchLocal2);
    Function.LocalGet(WasmScratchLocal1);
    EmitGuestMemoryLoad(*this, Copy->Size, EmitRepMovsProgress);
    Function.LocalSet(WasmMemoryResultLocal);
    Function.LocalGet(WasmScratchLocal0);
    Function.LocalGet(WasmMemoryResultLocal);
    EmitGuestMemoryStore(*this, Copy->Size, EmitRepMovsProgress);

    Function.LocalGet(WasmScratchLocal0);
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I64Add();
    Function.LocalSet(WasmScratchLocal0);
    Function.LocalGet(WasmScratchLocal1);
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I64Add();
    Function.LocalSet(WasmScratchLocal1);
    EmitLoopBodyEnd(*this, WasmScratchLocal2, EmitRepMovsProgress);

    Function.LocalGet(WasmScratchLocal0);
    // H2-w388: Match EmitRepMovsProgress:153 — keep completed 32-bit guest
    // EDI/ESI zero-extended across DF=0/DF=1 wraps at 0/0xffffffff.
    NormalizeIntegerTop(Function, GuestAddressSize);
    Function.LocalSet(DstOutputLocal);
    Function.LocalGet(WasmScratchLocal1);
    NormalizeIntegerTop(Function, GuestAddressSize);
    Function.LocalSet(SrcOutputLocal);
    return;
  }
  case IR::IROps::OP_WASMREPMEMSET32: {
    const auto* Set = IR.GetOp<IR::IROp_WasmRepMemSet32>(CodeNode);
    Require(Set != nullptr, "Wasm64 WasmRepMemSet32 lowering missing payload");
    const uint32_t ElementSize = ScalarSize(Set->Size);
    const uint32_t ResultLocal = LocalForRegister(IR::PhysicalRegister(CodeNode));
    EmitValue(Function, IR, Set->Addr, GuestEntry);
    NormalizeIntegerTop(Function, IR::OpSize::i32Bit);
    Function.LocalSet(WasmScratchLocal0);
    EmitValue(Function, IR, Set->Length, GuestEntry);
    NormalizeIntegerTop(Function, IR::OpSize::i32Bit);
    Function.LocalSet(WasmScratchLocal1);
    EmitValue(Function, IR, Set->Value, GuestEntry);
    Function.LocalSet(WasmScratchLocal2);
    EmitStringStride(Function, IR, Set->Direction, ElementSize, GuestEntry, WasmArithmeticResultLocal);

    EmitBulkSetFastPath(*this, WasmScratchLocal0, Set->Prefix, true, WasmScratchLocal1, WasmScratchLocal2,
                        ElementSize, EmitRepProgress32<false>);

    EmitLoopBodyStart(Function, WasmScratchLocal1);
    EmitRepAddress32(*this, WasmScratchLocal0, Set->Prefix);
    Function.LocalGet(WasmScratchLocal2);
    EmitGuestMemoryStore(*this, Set->Size, EmitRepProgress32<false>);
    AdvanceRepOffset32(Function, WasmScratchLocal0);
    EmitLoopBodyEnd(*this, WasmScratchLocal1, EmitRepProgress32<false>);

    Function.LocalGet(WasmScratchLocal0);
    Function.LocalSet(ResultLocal);
    return;
  }
  case IR::IROps::OP_WASMREPMEMCPY32: {
    const auto* Copy = IR.GetOp<IR::IROp_WasmRepMemCpy32>(CodeNode);
    Require(Copy != nullptr, "Wasm64 WasmRepMemCpy32 lowering missing payload");
    const uint32_t ElementSize = ScalarSize(Copy->Size);
    const uint32_t DstOutputLocal = StringOutputLocal(IR, Copy->OutDstAddress, "addr32 REP MOVS destination offset");
    const uint32_t SrcOutputLocal = StringOutputLocal(IR, Copy->OutSrcAddress, "addr32 REP MOVS source offset");
    Require(DstOutputLocal != SrcOutputLocal, "Wasm64 addr32 REP MOVS destination and source outputs alias");

    EmitValue(Function, IR, Copy->Dest, GuestEntry);
    NormalizeIntegerTop(Function, IR::OpSize::i32Bit);
    Function.LocalSet(WasmScratchLocal0);
    EmitValue(Function, IR, Copy->Src, GuestEntry);
    NormalizeIntegerTop(Function, IR::OpSize::i32Bit);
    Function.LocalSet(WasmScratchLocal1);
    EmitValue(Function, IR, Copy->Length, GuestEntry);
    NormalizeIntegerTop(Function, IR::OpSize::i32Bit);
    Function.LocalSet(WasmScratchLocal2);
    EmitStringStride(Function, IR, Copy->Direction, ElementSize, GuestEntry, WasmArithmeticResultLocal);

    EmitBulkCopyFastPath(*this, WasmScratchLocal0, Copy->DstPrefix, WasmScratchLocal1, Copy->SrcPrefix, true,
                         WasmScratchLocal2, ElementSize, EmitRepProgress32<true>);

    EmitLoopBodyStart(Function, WasmScratchLocal2);
    EmitRepAddress32(*this, WasmScratchLocal1, Copy->SrcPrefix);
    EmitGuestMemoryLoad(*this, Copy->Size, EmitRepProgress32<true>);
    Function.LocalSet(WasmMemoryResultLocal);
    EmitRepAddress32(*this, WasmScratchLocal0, Copy->DstPrefix);
    Function.LocalGet(WasmMemoryResultLocal);
    EmitGuestMemoryStore(*this, Copy->Size, EmitRepProgress32<true>);
    AdvanceRepOffset32(Function, WasmScratchLocal0);
    AdvanceRepOffset32(Function, WasmScratchLocal1);
    EmitLoopBodyEnd(*this, WasmScratchLocal2, EmitRepProgress32<true>);

    Function.LocalGet(WasmScratchLocal0);
    Function.LocalSet(DstOutputLocal);
    Function.LocalGet(WasmScratchLocal1);
    Function.LocalSet(SrcOutputLocal);
    return;
  }
  default: EmitUnsupported(IROp); return;
  }
}

} // namespace FEXCore::CPU::Wasm64
