// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#if defined(WAFEX_SNAPSHOT_COMPILER)
#include "Snapshot.h"
#include "Runtime/SnapshotFrame.h"
#endif

#include <array>
#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
#if defined(WAFEX_SNAPSHOT_COMPILER)
extern uint32_t GetSelectiveLocalFastMemMask();
#endif
namespace {
#if defined(WAFEX_SNAPSHOT_COMPILER)
// This metadata is only for snapshot tracing and precise restart. Both
// providers use the normal FastMem lowering, page cache and helper ABI.
void EmitSnapshotLocation(LoweringContext& Context, bool Unconditional = true) {
  if (!memory_snapshot()) return;
  const uint64_t AccessPC = Context.CurrentGuestRIP;
  // H1-w245a (#2418/#2451): In ExactInsnBudgetMode, EmitChargeCurrentBlockBudget
  // already accounts completed prior BBs in `consumed = dispatch_budget - remaining`.
  // SnapshotCompleted must therefore be BB-local so consumed + completed never
  // double-counts prior BBs (SnapshotDispatch.c:859/868/898).
  const uint32_t CompletedInsns =
    Context.ExactInsnBudgetMode ? Context.CurrentBlockCompletedInsns : snapshot_prefix(Context.CurrentGuestRIP);
  const uint64_t Completed = uint64_t{CompletedInsns} | (uint64_t{isolated_rmw()} << 32);
  if (Context.HasLastSnapshotLocation &&
      Context.LastSnapshotAccessPC == AccessPC &&
      Context.LastSnapshotCompleted == Completed) {
    return;
  }
  auto& F = Context.Function;
  F.LocalGet(WasmStateParameter);
  F.I64Const(static_cast<int64_t>(AccessPC));
  Require(F.I64Store(SnapshotAccessPC), "snapshot memory position");
  F.LocalGet(WasmStateParameter);
  // Two adjacent little-endian u32 fields. A cold RMW read must request
  // write permission, including on the first half of a split operand.
  F.I64Const(static_cast<int64_t>(Completed));
  Require(F.I64Store(SnapshotCompleted), "snapshot prefix and write intent");
  if (Unconditional) {
    Context.HasLastSnapshotLocation = true;
    Context.LastSnapshotAccessPC = AccessPC;
    Context.LastSnapshotCompleted = Completed;
  }
}

// C3-w110: For module-internal 64-bit PageCache FastMem helpers (H2-w260
// PreferLocalFastMemHelpers), pass (AccessPC, Completed) to the helper so
// SnapshotAccessPC (+4160) and SnapshotCompleted (+4168) are written ONLY on
// the cold TLB-miss path right before ExternalGuestMemory::Resolve().
// Zero external ABI change, 100% generic Run->resolve(rip, completed) contract.

inline bool IsSelectiveLocalFastMemKind(const LoweringContext& Context, WasmFastMemKind Kind) {
  const uint32_t Idx = static_cast<uint32_t>(Kind);
  return Idx < 10u &&
         Context.FastMem != nullptr &&
         Context.FastMem->HoistTracker != nullptr &&
         (GetSelectiveLocalFastMemMask() & (1u << Idx)) != 0u;
}

inline bool CanSinkSnapshotLocationToLocalFastMem(const LoweringContext& Context, WasmFastMemKind Kind) {
  return memory_snapshot() &&
         Context.FastMem != nullptr &&
         (Context.FastMem->HoistTracker == nullptr || IsSelectiveLocalFastMemKind(Context, Kind)) &&
         Context.SystemImports != nullptr &&
         !Context.SystemImports->DirectFlatGuestMemory &&
         Context.HasHoistedPageCache &&
         Context.GuestAddressSize == IR::OpSize::i64Bit;
}

inline bool EmitFastMemMemoryCallMaybeSinkLoc(LoweringContext& Context, WasmFastMemKind Kind, uint32_t Import) {
  if (CanSinkSnapshotLocationToLocalFastMem(Context, Kind)) {
    auto& F = Context.Function;
    F.LocalGet(WasmPageCacheLocal);
    F.LocalGet(WasmMemorySeqReadTagLocal);
    const uint64_t AccessPC = Context.CurrentGuestRIP;
    const uint32_t CompletedInsns =
      Context.ExactInsnBudgetMode ? Context.CurrentBlockCompletedInsns : snapshot_prefix(Context.CurrentGuestRIP);
    const uint64_t Completed = uint64_t{CompletedInsns} | (uint64_t{isolated_rmw()} << 32);
    F.I64Const(static_cast<int64_t>(AccessPC));
    F.I64Const(static_cast<int64_t>(Completed));
    if (IsSelectiveLocalFastMemKind(Context, Kind)) {
      WasmImportTracker* SavedHoist = Context.FastMem->HoistTracker;
      Context.FastMem->HoistTracker = nullptr;
      const bool Ok = Context.EmitFastMemCall(Kind, Import);
      Context.FastMem->HoistTracker = SavedHoist;
      return Ok;
    }
    return Context.EmitFastMemCall(Kind, Import);
  }
  return Context.EmitFastMemMemoryCall(Kind, Import);
}

#if defined(WAFEX_SNAPSHOT_COMPILER)
// Emit the exact WasmMemoryPageCache TLB hit check (matching IRCompiler.cpp:2563-2630
// and fastmem-helpers-wasm.mjs:6-114) inline inside the caller block. On a TLB hit,
// performs the guest load/store directly with ZERO EmitSnapshotLocation (+4160/+4168)
// stores and ZERO cross-module WafexFastMem* call. On miss (or cross-page / perm
// mismatch), falls through to the cold miss path that writes SnapshotAccessPC/
// SnapshotCompleted before invoking WafexFastMem* -> ExternalGuestMemory::Resolve.
} // namespace

// H2-w384: Coalesce adjacent same-page accesses sharing a base register without
// speculative faults. Checks ((base - MruPage) <= (4096 - SpanEnd)) && MruPage != 0
// strictly per direction (IsLoad: Read never satisfies Write). On miss, callers
// fall back to per-instruction EmitInlineTLBCheckToMiss with exact RIP/RFLAGS.
bool EmitSamePageSpanPreCheck(LoweringContext& Context, bool IsLoad, uint32_t BaseLocal, uint32_t SpanEnd) {
  if (!Context.HasMruPageCache || BaseLocal == UINT32_MAX || SpanEnd == 0 || SpanEnd > 4096u) {
    return false;
  }
  auto& F = Context.Function;
  const uint32_t MruPageLocal = IsLoad ? WasmMruReadPageLocal : WasmMruWritePageLocal;
  F.LocalGet(BaseLocal);
  F.LocalGet(MruPageLocal);
  F.I64Sub();
  F.I64Const(static_cast<int64_t>(4096u - SpanEnd));
  F.I64LeU();
  F.LocalGet(MruPageLocal);
  F.I64Eqz();
  F.I32Eqz();
  F.I32And();
  auto& Span = IsLoad ? Context.ProvenReadPageSpan : Context.ProvenWritePageSpan;
  Span = {BaseLocal, 0u, SpanEnd};
  return true;
}

namespace {

bool TryEmitCoalescedSamePageAddr(LoweringContext& Context, bool IsLoad, uint32_t BaseLocal,
                                  uint32_t Off, uint32_t Width) {
  if (!Context.HasMruPageCache || !Context.TryMatchProvenPageSpan(IsLoad, BaseLocal, Off, Width)) {
    return false;
  }
  auto& F = Context.Function;
  const uint32_t MruDeltaLocal = IsLoad ? WasmMruReadDeltaLocal : WasmMruWriteDeltaLocal;
  F.LocalGet(BaseLocal);
  if (Off != 0) {
    F.I64Const(static_cast<int64_t>(Off));
    F.I64Add();
  }
  F.LocalGet(MruDeltaLocal);
  F.I64Add();
  if (Context.SystemImports != nullptr && Context.SystemImports->UseMem32Table32) {
    F.I32WrapI64();
  }
  return true;
}

bool CanUseInlineExternalTLB(const LoweringContext& Context, GuestMemoryFaultEmitter EmitFaultState, uint32_t FlatOffset, bool AllowInlineTLB = true, WasmFastMemKind Kind = WasmFastMemKind::Load64) {
  if (!AllowInlineTLB || Context.Span.Mode == LoweringContext::MemorySpan::EmitMode::Slow) {
    return false;
  }
  // H3-w268: Skip redundant InlineTlbProbe wrapper when L0 register MRU is off
  // and the access already lowers to a module-internal local FastMem helper
  // (prevents duplicate hash-TLB check + bloat on libz deflate_b2f8/slide_*).
  if (!Context.HasMruPageCache && CanSinkSnapshotLocationToLocalFastMem(Context, Kind)) {
    return false;
  }
  return memory_snapshot() &&
         Context.SystemImports != nullptr &&
         Context.SystemImports->HoistFastMemHelpers &&
         Context.SystemImports->InlineExternalTLB &&
         !Context.SystemImports->ExternalMMMTrackEnabled &&
         !Context.SystemImports->DirectFlatGuestMemory &&
         Context.HasHoistedPageCache &&
         Context.FastMem != nullptr &&
         Context.GuestAddressSize == IR::OpSize::i64Bit &&
         !isolated_rmw() &&
         !isolated_split_store() &&
         !EmitFaultState &&
         FlatOffset == 0;
}

bool EmitInlineTLBCheckToMiss(LoweringContext& Context, uint32_t Width, bool IsLoad) {
  auto& F = Context.Function;
  constexpr uint32_t EntryGuestPage = 128; // offsetof(WasmMemoryPageCache, Entries) + GuestPage
  constexpr uint32_t EntryPerms = 144;     // Entries + Perms (Perms:u32 | EntryEpoch:u32)
  constexpr uint32_t EntryHostDelta = 152;
  constexpr uint32_t IndexMask = 524256;   // (16384 - 1) * 32
  const bool UseL0Mru = Context.HasMruPageCache;
  // H3-w272: 2-slot alternating-base L0 MRU using already-allocated
  // WasmMru{Read,Write}2{Page,Delta}Local (strictly perm-separated: Read
  // never satisfies Write; skips QuadReadMru/MultiPageBucketMru loops).
  const bool UseL0Mru2 =
    UseL0Mru && !Context.HasMultiPageBucketMru &&
    (IsLoad ? !Context.HasQuadReadMru : Context.HasDualWriteMru);
  const bool IsW32 = Context.SystemImports->UseMem32Table32;
  const uint32_t MruPageLocal = IsLoad ? WasmMruReadPageLocal : WasmMruWritePageLocal;
  const uint32_t MruDeltaLocal = IsLoad ? WasmMruReadDeltaLocal : WasmMruWriteDeltaLocal;
  const uint32_t MruPage2Local = IsLoad ? WasmMruRead2PageLocal : WasmMruWrite2PageLocal;
  const uint32_t MruDelta2Local = IsLoad ? WasmMruRead2DeltaLocal : WasmMruWrite2DeltaLocal;

  // L0 register-only MRU check inside loops: skips all 30 hash-TLB instructions
  // (3 memory loads + 2 shifts + xor + mask) when hitting the same 4 KiB page.
  // C1-w154: in w32 mode, $tlb_ready returns i32 hostPtr directly (eliminating
  // WrapOneValueStoreAddr on every L0-MRU store and both entryPtr wraps on miss).
  if (UseL0Mru) {
    // H3-w281: Return HostDelta (i64) from $tlb_ready and compute addr + delta
    // (and w32 i32.wrap_i64) once after $tlb_ready ends, eliminating duplicate
    // local.get/i64.add/i32.wrap_i64 sequences across slot1, slot2, and probe hits.
    F.Block(CodeEmitter::ValType::I64); // $tlb_ready: returns HostDelta
      F.Block(); // $l0_miss
        // H3-w281b: Fuse page-range check and uninitialized-page (0) guard into
        // one conditional branch (i32.or; br_if), saving 1 byte and 1 branch per slot.
        F.LocalGet(WasmMemFastAddrLocal);
        F.LocalGet(MruPageLocal);
        F.I64Sub();
        F.I64Const(static_cast<int64_t>(4096u - Width));
        F.I64GtU();
        F.LocalGet(MruPageLocal);
        F.I64Eqz();
        F.I32Or();
        // H3-w308: Mark L0 MRU & TLB probe miss exits cold (BrIfUnlikely).
        Require(F.BrIfUnlikely(0), "inline L0 MRU miss br_if");
        F.LocalGet(MruDeltaLocal);
        Require(F.Br(1), "inline L0 MRU hit");
      F.End(); // $l0_miss
      if (UseL0Mru2) {
        F.Block(); // $l0_miss_2
          F.LocalGet(WasmMemFastAddrLocal);
          F.LocalGet(MruPage2Local);
          F.I64Sub();
          F.I64Const(static_cast<int64_t>(4096u - Width));
          F.I64GtU();
          F.LocalGet(MruPage2Local);
          F.I64Eqz();
          F.I32Or();
          Require(F.BrIfUnlikely(0), "inline L0 MRU slot2 miss br_if");
          F.LocalGet(MruDelta2Local);
          Require(F.Br(1), "inline L0 MRU slot2 hit");
        F.End(); // $l0_miss_2
      }
  }
  // Outline the 30-op hash-TLB probe into one module-internal helper
  // (0x9502 is untouched byte-for-byte; L0 MRU check above stays inline).
  (void)EntryPerms;
  (void)IndexMask;
  const uint64_t PermMask = 0xffffffff00000000ULL | (IsLoad ? 1ULL : 2ULL);
  F.LocalGet(WasmMemFastAddrLocal);
  F.LocalGet(WasmPageCacheLocal);
  F.I64Const(std::bit_cast<int64_t>(PermMask));
  F.LocalGet(WasmMemorySeqReadTagLocal);
  if (!IsLoad) {
    F.I64Const(3);
    F.I64Xor();
  }
  F.I64Const(static_cast<int64_t>(4096u - Width));
  if (IsW32 && !UseL0Mru) {
    // w32 fast path: probe returns i32 hostPtr (0 on miss / safe fallthrough),
    // eliminating both entry-ptr and host-ptr i32.wrap_i64 ops at every caller.
    Context.FastMem->EmitCall(F, WasmFastMemKind::InlineTlbProbeAddr32, 0);
    F.LocalTee(WasmMemFastPtr32Local);
    F.I32Eqz();
    Require(F.BrIfUnlikely(0), "inline TLB probe addr32 miss br_if");
    F.LocalGet(WasmMemFastPtr32Local);
    return true;
  }
  Context.FastMem->EmitCall(F, WasmFastMemKind::InlineTlbProbe, 0);
  if (IsW32) {
    // C1-w154: w32 InlineTlbProbe returns i32 Entry32 (0 on miss).
    F.LocalTee(WasmMemFastPtr32Local);
    F.I32Eqz();
    Require(F.BrIfUnlikely(UseL0Mru ? 1 : 0), "inline TLB probe entry32 miss br_if");
    F.SetAddressMode(CodeEmitter::ModuleConfig {
        CodeEmitter::TableIndexWidth::I32,
        CodeEmitter::MemoryAddressWidth::I64});
    if (UseL0Mru2) {
      F.LocalGet(MruPageLocal);
      F.LocalSet(MruPage2Local);
      F.LocalGet(MruDeltaLocal);
      F.LocalSet(MruDelta2Local);
    }
    // H3-w308: Compute aligned GuestPage directly from addr & ~4095 (avoids
    // dependent memory load from EntryGuestPage on every hash-TLB refill).
    (void)EntryGuestPage;
    F.LocalGet(WasmMemFastAddrLocal);
    F.I64Const(std::bit_cast<int64_t>(~UINT64_C(4095)));
    F.I64And();
    F.LocalSet(MruPageLocal);
    F.LocalGet(WasmMemFastPtr32Local);
    Require(F.I64Load(EntryHostDelta, 3), "inline TLB load HostDelta");
    F.LocalTee(MruDeltaLocal);
    Context.InvalidateVerifiedSpansForDelta(MruDeltaLocal);
    if (UseL0Mru2) {
      Context.InvalidateVerifiedSpansForDelta(MruDelta2Local);
    }
    F.SetAddressMode(CodeEmitter::ModuleConfig {
        CodeEmitter::TableIndexWidth::I32,
        CodeEmitter::MemoryAddressWidth::I32});
    F.End(); // $tlb_ready
    F.LocalGet(WasmMemFastAddrLocal);
    F.I64Add();
    F.I32WrapI64();
    return true;
  }
  F.LocalTee(WasmMemFastPtrLocal);
  F.I64Eqz();
  Require(F.BrIfUnlikely(UseL0Mru ? 1 : 0), "inline TLB probe miss br_if");
  // Hit: compute HostDelta, populate L0 MRU if enabled, push hostPtr = addr + HostDelta
  if (UseL0Mru2) {
    F.LocalGet(MruPageLocal);
    F.LocalSet(MruPage2Local);
    F.LocalGet(MruDeltaLocal);
    F.LocalSet(MruDelta2Local);
  }
  if (UseL0Mru) {
    // H3-w308: Compute aligned GuestPage directly from addr & ~4095 (avoids
    // dependent memory load from EntryGuestPage on every hash-TLB refill).
    (void)EntryGuestPage;
    F.LocalGet(WasmMemFastAddrLocal);
    F.I64Const(std::bit_cast<int64_t>(~UINT64_C(4095)));
    F.I64And();
    F.LocalSet(MruPageLocal);
    F.LocalGet(WasmMemFastPtrLocal);
    Require(F.I64Load(EntryHostDelta, 3), "inline TLB load HostDelta");
    F.LocalTee(MruDeltaLocal);
    Context.InvalidateVerifiedSpansForDelta(MruDeltaLocal);
    if (UseL0Mru2) {
      Context.InvalidateVerifiedSpansForDelta(MruDelta2Local);
    }
    F.End(); // $tlb_ready
    F.LocalGet(WasmMemFastAddrLocal);
    F.I64Add();
  } else {
    F.LocalGet(WasmMemFastPtrLocal);
    Require(F.I64Load(EntryHostDelta, 3), "inline TLB load HostDelta");
    F.LocalGet(WasmMemFastAddrLocal);
    F.I64Add();
  }
  return false;
}
#endif

#if defined(WAFEX_SNAPSHOT_COMPILER)
thread_local uint32_t g_active_rmw_saved_flags_base = 0u;
// H2-w393: Per-instruction REPE/REPNE CMPS/SCAS entry-EFLAGS local base
// (PF:i64, AF:i64, normalized NZCV:i32); strictly 0 outside decoded REP CMPS/SCAS.
thread_local uint32_t g_active_rep_entry_flags_base = 0u;
#endif

void EmitSnapshotFault(LoweringContext& Context, GuestMemoryFaultEmitter EmitProgress, bool MaterializeGuestState = true, bool AccessPCInFrame = false) {
  auto& F = Context.Function;
  const unsigned Completed = snapshot_prefix(Context.CurrentGuestRIP);
  if (snapshot_normalize_carry(Completed)) {
    // Same CF conversion as Op_CarryArithmetic(OP_CARRYINVERT), but only
    // on the returning edge. The continuing block still owns its local CF.
    F.LocalGet(WasmNZCVLocal);
    F.I32Const(1 << 29);
    F.I32Xor();
    F.LocalSet(WasmNZCVLocal);
  }
  auto EmitRestorePreRmwFlags = [&]() {
    F.LocalGet(g_active_rmw_saved_flags_base);
    F.LocalSet(WasmFixedRegisterLocalBase + GuestPFRegister);
    F.LocalGet(g_active_rmw_saved_flags_base + 1u);
    F.LocalSet(WasmFixedRegisterLocalBase + GuestAFRegister);
    F.LocalGet(g_active_rmw_saved_flags_base + 2u);
    if (snapshot_normalize_carry(Completed)) {
      F.I32Const(1 << 29);
      F.I32Xor();
    }
    F.LocalSet(WasmNZCVLocal);
  };
  bool HasSmcSelectedRIP = false;
  bool RmwFlagsRestored = false;
  if (!EmitProgress) {
    // Cold-only post-store Case-B dual-VA SMC redispatch (Grant.present == 2).
    // snapshot_normalize_carry(Completed) above already ran on this cold edge.
    const bool IsCall = snapshot_is_call_at(Context.CurrentGuestRIP);
    const uint64_t NextRIP = IsCall ? 0 : snapshot_next_rip(Context.CurrentGuestRIP);
    if (Context.SystemImports != nullptr && Context.SystemImports->ExternalMMMTrackStage2) {
      report_stage2_carry_trace(static_cast<uint32_t>(Context.CurrentGuestRIP), Completed,
                                snapshot_normalize_carry(Completed),
                                Context.PendingCarryInvert,
                                static_cast<uint32_t>(NextRIP), IsCall);
    }
    if (IsCall) {
      // CALL's stack push already committed: clear synthetic SMC flag and let
      // CALL finish branching to CalleeRIP (cache epoch forces clean re-fetch).
      F.LocalGet(WasmStateParameter);
      Require(F.I32Load8U(SnapshotFaultCode), "snapshot CALL SMC si_code");
      F.I32Const(SnapshotSmcSiCode);
      F.I32Eq();
      F.LocalGet(WasmStateParameter);
      Require(F.I32Load16U(SnapshotFaultError), "snapshot CALL SMC err_code");
      F.I32Const(SnapshotSmcRedispatch);
      F.I32Eq();
      F.I32And();
      F.IfUnlikely();
      F.LocalGet(WasmStateParameter);
      F.I32Const(0);
      Require(F.I32Store8(SnapshotFaultFlag), "clear CALL SMC flag");
      F.End();
    } else if (NextRIP != 0) {
      const bool Stage2NeedsCommittedFlags =
        Context.SystemImports != nullptr && Context.SystemImports->ExternalMMMTrackStage2;
      if (MaterializeGuestState && !Stage2NeedsCommittedFlags && !isolated_rmw() &&
          Context.SharedSmcColdExitDepth != 0 &&
          g_active_rmw_saved_flags_base == 0u && g_active_rep_entry_flags_base == 0u) {
        // H1 W244/W259: jump to the single shared SMC check block.
        // When SnapshotAccessPC already holds CurrentGuestRIP and InsnLen is
        // in [1, 15], push only the 1-byte InsnLen instead of two 48-bit PCs;
        // SharedSmcColdExit loads AccessPC once into WasmActiveGuestRIPLocal
        // and computes NextRIP = AccessPC + InsnLen (cuts 14-16 B per cold arm,
        // zero hot-path overhead).
        const auto Depth = F.CurrentControlDepth();
        Require(Depth >= Context.SharedSmcColdExitDepth, "Wasm64 shared SMC cold exit block is not open");
        if (Context.ActiveDeferredReturnFlags.has_value()) {
          Context.EmitDeferredReturnFlagsReplay();
        } else if (Context.ActiveColdLoadFlagReplay.has_value()) {
          // C1-w148: Replay downgraded pre-load ADD/SUB flags on the SharedSmcColdExit cold edge.
          Context.EmitColdLoadFlagReplay();
        } else if (Context.EmitColdEdgeFlagReplay) {
          // C1-w152: Replay predecessor DeferredCondJumpTail flags on cold #PF exit only (0 hot-path ops).
          Context.EmitColdEdgeFlagReplay();
        }
        if (Context.EntryColdReloadGPRMask != 0u) {
          EmitRestoreGuestRegisters(F, GuestRegisterMask {Context.EntryColdReloadGPRMask, false, false, false, 0u});
        }
        const uint64_t InsnLen = NextRIP > Context.CurrentGuestRIP ? (NextRIP - Context.CurrentGuestRIP) : 0;
        if (AccessPCInFrame && InsnLen >= 1 && InsnLen <= 15) {
          F.I64Const(static_cast<int64_t>(InsnLen));
        } else {
          F.I64Const(static_cast<int64_t>(Context.CurrentGuestRIP));
          F.LocalSet(WasmActiveGuestRIPLocal);
          F.I64Const(static_cast<int64_t>(NextRIP));
        }
        Require(F.Br(Depth - Context.SharedSmcColdExitDepth), "Wasm64 could not branch to shared SMC cold exit");
        return;
      }
      // Stage 2 must pass through the local SMC branch below. The fast shared
      // path returns early and would skip committed-write NZCV/PF/AF materialization.
      // Select only SnapshotCompleted and WasmActiveGuestRIPLocal; fall through
      // to the SINGLE EmitMaterializeGuestRegisters / SharedColdExit path below
      // so zero duplicate register spills are emitted in ANY block.
      HasSmcSelectedRIP = true;
      F.I64Const(static_cast<int64_t>(Context.CurrentGuestRIP));
      F.LocalSet(WasmActiveGuestRIPLocal);
      F.LocalGet(WasmStateParameter);
      Require(F.I32Load8U(SnapshotFaultCode), "snapshot SMC si_code");
      F.I32Const(SnapshotSmcSiCode);
      F.I32Eq();
      F.LocalGet(WasmStateParameter);
      Require(F.I32Load16U(SnapshotFaultError), "snapshot SMC err_code");
      F.I32Const(SnapshotSmcRedispatch);
      F.I32Eq();
      F.I32And();
      F.IfUnlikely();
      F.LocalGet(WasmStateParameter);
      const uint32_t SmcCompletedInsns =
        Context.ExactInsnBudgetMode ? Context.CurrentBlockCompletedInsns : Completed;
      F.I64Const(static_cast<int64_t>(SmcCompletedInsns + 1u));
      Require(F.I64Store(SnapshotCompleted), "snapshot SMC completed+1");
      F.I64Const(static_cast<int64_t>(NextRIP));
      F.LocalSet(WasmActiveGuestRIPLocal);
      if (Context.SystemImports != nullptr && Context.SystemImports->ExternalMMMTrackStage2) {
        // The generic prefix normalization above applies the marker's carry
        // polarity. A committed Stage 2 exit must then apply the live
        // post-instruction polarity as well. Using marker != pending here
        // cancels the marker adjustment and loses one side of the transition
        // (notably for SBB followed by a non-flag-writing store).
        if (Context.PendingCarryInvert) {
          F.LocalGet(WasmNZCVLocal);
          F.I32Const(1 << 29);
          F.I32Xor();
          F.LocalSet(WasmNZCVLocal);
        }
        // The shared cold-exit mask is derived from the uninterrupted CFG.
        // A Stage 2 write may exit at this guest boundary before a later flag
        // writer, so publish the completed instruction's full flag state here.
        GuestRegisterMask CommittedFlags {};
        CommittedFlags.PF = true;
        CommittedFlags.AF = true;
        CommittedFlags.NZCV = true;
        EmitMaterializeGuestRegisters(F, CommittedFlags);
      }
      if (g_active_rmw_saved_flags_base != 0u) {
        F.Else();
        EmitRestorePreRmwFlags();
        RmwFlagsRestored = true;
      }
      F.End();
    }
  }
  // The isolated block entered with the complete pre-instruction frame.
  // Its speculative arithmetic flags must never escape a failed store.
  if (isolated_rmw()) {
    // SoftwareMM can fault on the read half (e.g. PROT_NONE). Report
    // the architectural write intent while preserving the other #PF bits.
    F.LocalGet(WasmStateParameter);
    F.LocalGet(WasmStateParameter);
    Require(F.I32Load8U(SnapshotFaultError), "snapshot RMW fault code");
    F.I32Const(2);
    F.I32Or();
    Require(F.I32Store8(SnapshotFaultError), "snapshot RMW fault write intent");
  } else if (MaterializeGuestState) {
    if (g_active_rmw_saved_flags_base != 0u && !RmwFlagsRestored) {
      // C1-w145: Restore pre-RMW PF/AF/NZCV on any non-SMC store-side fault.
      EmitRestorePreRmwFlags();
    } else if (g_active_rmw_saved_flags_base == 0u && Context.ActiveColdLoadFlagReplay.has_value()) {
      // C1-w148: Replay downgraded pre-load ADD/SUB flags only on cold #PF exit.
      Context.EmitColdLoadFlagReplay();
    } else if (g_active_rmw_saved_flags_base == 0u && Context.EmitColdEdgeFlagReplay) {
      // C1-w152: Replay predecessor DeferredCondJumpTail flags on cold #PF exit only (0 hot-path ops).
      Context.EmitColdEdgeFlagReplay();
    }
    // Route non-RMW, non-REP snapshot faults through SharedColdExit so
    // FlushLocalBudget, DirtyRegisters, and SnapshotRip are emitted once per
    // function instead of duplicated at every memory-access cold arm (~45-55%
    // smaller Wasm on 7-14-block functions). Soundness: IRCompiler.cpp:7041-7085
    // guarantees every register in AllDirtyRegisters is either prologue-loaded
    // or unconditionally defined before the first fault, branch, or memory op.
    if (!EmitProgress && Context.SharedColdExitDepth != 0 && g_active_rep_entry_flags_base == 0u) {
      if (!HasSmcSelectedRIP) {
        F.I64Const(static_cast<int64_t>(Context.CurrentGuestRIP));
        F.LocalSet(WasmActiveGuestRIPLocal);
      }
      if (Context.EntryColdReloadGPRMask != 0u) {
        EmitRestoreGuestRegisters(F, GuestRegisterMask {Context.EntryColdReloadGPRMask, false, false, false, 0u});
      }
      TryEmitSharedColdExit(Context, static_cast<WasmExitReason>(SnapshotTranslationMiss));
      return;
    }
    GuestRegisterMask FaultStoreMask = Context.ExitDirtyRegisters;
    FaultStoreMask.GPRMask &= ~Context.EntryColdReloadGPRMask;
    EmitMaterializeGuestRegisters(F, FaultStoreMask);
    // REP advances the string registers only after a complete element.
    // Publish those offsets last so a Linux fault retries the pending one.
    if (EmitProgress) EmitProgress(Context);
    if (g_active_rep_entry_flags_base != 0u) {
      // H2-w393: Intel SDM Vol.2 — restore normalized entry PF/AF/NZCV ONLY
      // for faults raised by the decoded REPE/REPNE CMPS/SCAS instruction.
      constexpr uint32_t RepPFOff = offsetof(FEXCore::Core::CpuStateFrame, State.pf_raw);
      constexpr uint32_t RepAFOff = offsetof(FEXCore::Core::CpuStateFrame, State.af_raw);
      constexpr uint32_t RepNZCVOff = offsetof(FEXCore::Core::CpuStateFrame, State.flags[FEXCore::X86State::RFLAG_NZCV_LOC]);
      F.LocalGet(WasmStateParameter);
      F.LocalGet(g_active_rep_entry_flags_base);
      Require(F.I64Store32(RepPFOff, 2), "Wasm64 REP CMPS/SCAS entry PF restore");
      F.LocalGet(WasmStateParameter);
      F.LocalGet(g_active_rep_entry_flags_base + 1u);
      Require(F.I64Store32(RepAFOff, 2), "Wasm64 REP CMPS/SCAS entry AF restore");
      F.LocalGet(WasmStateParameter);
      F.LocalGet(g_active_rep_entry_flags_base + 2u);
      Require(F.I32Store(RepNZCVOff, 2), "Wasm64 REP CMPS/SCAS entry NZCV restore");
    }
  }
  if (Context.HasLocalBudget) {
    EmitFlushLocalBudget(F);
  }
  F.LocalGet(WasmStateParameter);
  if (HasSmcSelectedRIP) {
    F.LocalGet(WasmActiveGuestRIPLocal);
  } else {
    F.I64Const(static_cast<int64_t>(Context.CurrentGuestRIP));
  }
  Require(F.I64Store(SnapshotRip), "snapshot restart RIP");
  F.I64Const(SnapshotTranslationMiss);
  F.Return();
}
#endif
  uint32_t VectorSizeBytes(IR::OpSize Size) {
    switch (Size) {
    case IR::OpSize::i8Bit: return 1;
    case IR::OpSize::i16Bit: return 2;
    case IR::OpSize::i32Bit: return 4;
    case IR::OpSize::i64Bit: return 8;
    case IR::OpSize::i128Bit: return 16;
    default:
      Require(false, "Wasm64 guest vector memory access requires an 8/16/32/64/128-bit size (got {})", static_cast<uint8_t>(Size));
      return 0;
    }
  }

  uint32_t RequireImport(const WasmSystemImports* Imports, std::optional<uint32_t> WasmSystemImports::*ImportMember, const char* Operation) {
    Require(Imports != nullptr, "Wasm64 {} has no system-import table", Operation);
    const auto& Import = Imports->*ImportMember;
    Require(Import.has_value(), "Wasm64 {} has no guest-memory helper import", Operation);
    return *Import;
  }

void EmitMemoryFaultIfOnStack(LoweringContext& Context, bool MaterializeGuestState, GuestMemoryFaultEmitter EmitFaultState, bool AccessPCInFrame = false) {
  Context.Function.IfUnlikely();
#if defined(WAFEX_SNAPSHOT_COMPILER)
  if (memory_snapshot()) {
    Require(MaterializeGuestState || !EmitFaultState, "unsupported snapshot fault protocol");
    EmitSnapshotFault(Context, EmitFaultState, MaterializeGuestState, AccessPCInFrame);
    Context.Function.End();
    return;
  }
#endif
  // This arm exits. The success path still has a pending marker and may
  // encounter another faulting access before the next guest instruction.
  if (MaterializeGuestState && Context.PendingGuestRIP) {
    Context.EmitPendingGuestRIP();
  }

  // The helper has already recorded the precise signal, trap, and faulting
  // address. Materialize guest state and return that record without replacing it.
  // A thunk call enters here with its frame already materialized at the call RIP.
  if (MaterializeGuestState && !EmitFaultState && Context.SharedColdExitDepth != 0) {
    auto& F = Context.Function;
    F.I64Const(static_cast<int64_t>(Context.CurrentGuestRIP));
    F.LocalSet(WasmActiveGuestRIPLocal);
  }
  if (MaterializeGuestState && !EmitFaultState && Context.SharedColdExitDepth != 0 && Context.EntryColdReloadGPRMask != 0u) {
    EmitRestoreGuestRegisters(Context.Function, GuestRegisterMask {Context.EntryColdReloadGPRMask, false, false, false, 0u});
  }
  if (MaterializeGuestState && !EmitFaultState && TryEmitSharedColdExit(Context, WasmExitReason::GuestFault)) {
    Context.Function.End();
    return;
  }
  if (Context.HasLocalBudget) {
    EmitFlushLocalBudget(Context.Function);
  }
  if (MaterializeGuestState) {
    GuestRegisterMask FaultStoreMask = Context.ExitDirtyRegisters;
    FaultStoreMask.GPRMask &= ~Context.EntryColdReloadGPRMask;
    EmitMaterializeGuestRegisters(Context.Function, FaultStoreMask);
    EmitPublishGuestRIP(Context.Function);
  }
  if (EmitFaultState) {
    EmitFaultState(Context);
  }
  Context.Function.I64Const(static_cast<int64_t>(WasmExitReason::GuestFault));
  Context.Function.Return();

  Context.Function.End();
}

void EmitMemoryFaultCheck(LoweringContext& Context, bool MaterializeGuestState, GuestMemoryFaultEmitter EmitFaultState, bool AccessPCInFrame = false) {
  constexpr uint32_t FaultFlagOffset = offsetof(FEXCore::Core::CpuStateFrame, SynchronousFaultData) +
                                       offsetof(FEXCore::Core::CpuStateFrame::SynchronousFaultDataStruct, FaultToTopAndGeneratedException);

  Context.Function.LocalGet(WasmStateParameter);
  Require(Context.Function.I32Load8U(FaultFlagOffset), "Wasm64 could not read the guest-memory synchronous-fault flag");
  EmitMemoryFaultIfOnStack(Context, MaterializeGuestState, EmitFaultState, AccessPCInFrame);
}

void EmitAtomicMemoryFaultCheck(LoweringContext& Context) {
#if defined(WAFEX_SNAPSHOT_COMPILER)
  if (!Context.SystemImports || !Context.SystemImports->ExternalMMMTrackStage2) {
    EmitMemoryFaultCheck(Context, true, {}, true);
    return;
  }

  // A committed Stage 2 code-page write must finish this guest instruction's
  // register and flag updates before the dispatcher exits. Defer only the
  // synthetic post-store redispatch marker; ordinary guest faults still exit
  // at the atomic access below.
  auto& F = Context.Function;
  F.LocalGet(WasmStateParameter);
  Require(F.I32Load8U(SnapshotFaultFlag), "Stage 2 atomic load fault flag");
  F.I32Eqz();
  F.I32Eqz();
  F.LocalGet(WasmStateParameter);
  Require(F.I32Load8U(SnapshotFaultCode), "Stage 2 atomic load fault code");
  F.I32Const(SnapshotSmcSiCode);
  F.I32Eq();
  F.I32And();
  F.LocalGet(WasmStateParameter);
  Require(F.I32Load16U(SnapshotFaultError), "Stage 2 atomic load fault error");
  F.I32Const(SnapshotSmcRedispatch);
  F.I32Eq();
  F.I32And();
  F.I32Eqz();
  F.If();
    EmitMemoryFaultCheck(Context, true, {}, true);
  F.End();
#else
  EmitMemoryFaultCheck(Context, true, {}, true);
#endif
}

} // namespace

#if defined(WAFEX_SNAPSHOT_COMPILER)
void SetActiveRmwSavedFlagsBase(uint32_t LocalBase) noexcept {
  g_active_rmw_saved_flags_base = LocalBase;
}
void SetActiveRepEntryFlagsBase(uint32_t LocalBase) noexcept {
  g_active_rep_entry_flags_base = LocalBase;
}
#endif

void EmitGuestMemoryFaultCheck(LoweringContext& Context, bool MaterializeGuestState, GuestMemoryFaultEmitter EmitFaultState) {
  EmitMemoryFaultCheck(Context, MaterializeGuestState, EmitFaultState);
}

bool TryExtractFlatConstOffset(const LoweringContext& Ctx, IR::OrderedNodeWrapper Offset,
                               IR::MemOffsetType OffsetType, uint8_t OffsetScale, uint32_t& OutDisp) {
  if (!Ctx.SystemImports || !Ctx.SystemImports->DirectFlatGuestMemory ||
      Ctx.GuestAddressSize != IR::OpSize::i64Bit || Offset.IsInvalid()) {
    return false;
  }
  uint64_t RawConst = 0;
  if (!Ctx.TryResolveConstantValue(Offset, RawConst)) {
    return false;
  }
  int64_t Extended = 0;
  switch (OffsetType) {
  case IR::MemOffsetType::SXTX: Extended = std::bit_cast<int64_t>(RawConst); break;
  case IR::MemOffsetType::UXTW: Extended = static_cast<int64_t>(static_cast<uint32_t>(RawConst)); break;
  case IR::MemOffsetType::SXTW: Extended = static_cast<int64_t>(static_cast<int32_t>(static_cast<uint32_t>(RawConst))); break;
  default: return false;
  }
  const __int128 Scaled = static_cast<__int128>(Extended) * static_cast<__int128>(OffsetScale);
  if (Scaled <= 0 || Scaled > 0x7fffffffLL) {
    return false;
  }
  OutDisp = static_cast<uint32_t>(Scaled);
  return true;
}

void EmitGuestMemoryLoad(LoweringContext& Context, IR::OpSize Size, GuestMemoryFaultEmitter EmitFaultState, uint32_t FlatOffset, bool AllowInlineTLB) {
  // H2-w398: Unconditionally consume single-use coalesced hint so fallback paths never leak it.
  const auto SpanHint = Context.ActiveCoalescedSpan;
  Context.ActiveCoalescedSpan.Clear();
  (void)SpanHint;
  const uint32_t Width = ScalarSize(Size);
#if defined(WAFEX_SNAPSHOT_COMPILER)
  WasmFastMemKind Kind = WasmFastMemKind::Load64;
  switch (Width) {
  case 1: Kind = WasmFastMemKind::Load8; break;
  case 2: Kind = WasmFastMemKind::Load16; break;
  case 4: Kind = WasmFastMemKind::Load32; break;
  case 8: Kind = WasmFastMemKind::Load64; break;
  default: Require(false, "Wasm64 unsupported scalar load width {}", Width); break;
  }
  if (CanUseInlineExternalTLB(Context, EmitFaultState, FlatOffset, AllowInlineTLB, Kind)) {
    // H2-w387: Single-use coalesced same-page read fast path (strictly IsLoad==true).
    if (SpanHint.BaseLocal != UINT32_MAX && SpanHint.IsLoad &&
        Context.TryMatchProvenPageSpan(true, SpanHint.BaseLocal, SpanHint.Offset, Width)) {
      auto& F = Context.Function;
      F.Drop(); // discard pre-computed addr; reuse verified BaseLocal + Offset + MruReadDeltaLocal
      Require(TryEmitCoalescedSamePageAddr(Context, true, SpanHint.BaseLocal, SpanHint.Offset, Width), "coalesced read addr");
      const bool IsW32 = Context.SystemImports != nullptr && Context.SystemImports->UseMem32Table32;
      if (IsW32) {
        F.SetAddressMode(CodeEmitter::ModuleConfig {CodeEmitter::TableIndexWidth::I32, CodeEmitter::MemoryAddressWidth::I64});
      }
      switch (Width) {
      case 1: Require(F.I64Load8U(0, 0), "coalesced load8"); break;
      case 2: Require(F.I64Load16U(0, 0), "coalesced load16"); break;
      case 4: Require(F.I64Load32U(0, 0), "coalesced load32"); break;
      case 8: Require(F.I64Load(0, 0), "coalesced load64"); break;
      }
      if (IsW32) {
        F.SetAddressMode(CodeEmitter::ModuleConfig {CodeEmitter::TableIndexWidth::I32, CodeEmitter::MemoryAddressWidth::I32});
      }
      return;
    }
    const uint32_t Import = RequireImport(Context.SystemImports, &WasmSystemImports::MemoryLoad, "guest scalar load");
    auto& F = Context.Function;
    F.LocalSet(WasmMemFastAddrLocal); // addr
    F.Block(CodeEmitter::ValType::I64); // $done: returns loaded i64
      F.Block(); // $miss
        const bool AddrIsI32 = EmitInlineTLBCheckToMiss(Context, Width, true);
        if (AddrIsI32) {
          F.SetAddressMode(CodeEmitter::ModuleConfig {
              CodeEmitter::TableIndexWidth::I32,
              CodeEmitter::MemoryAddressWidth::I64});
        }
        switch (Width) {
        case 1: Require(F.I64Load8U(0, 0), "inline TLB load8"); break;
        case 2: Require(F.I64Load16U(0, 0), "inline TLB load16"); break;
        case 4: Require(F.I64Load32U(0, 0), "inline TLB load32"); break;
        case 8: Require(F.I64Load(0, 0), "inline TLB load64"); break;
        }
        if (AddrIsI32) {
          F.SetAddressMode(CodeEmitter::ModuleConfig {
              CodeEmitter::TableIndexWidth::I32,
              CodeEmitter::MemoryAddressWidth::I32});
        }
        Require(F.Br(1), "inline TLB load done");
      F.End(); // $miss
      if (!CanSinkSnapshotLocationToLocalFastMem(Context, Kind)) {
        EmitSnapshotLocation(Context, false);
      }
      F.LocalGet(WasmMemFastAddrLocal);
      F.LocalGet(WasmStateParameter);
      Require(EmitFastMemMemoryCallMaybeSinkLoc(Context, Kind, Import), "inline TLB miss requires FastMem load");
      EmitMemoryFaultIfOnStack(Context, true, EmitFaultState, true);
    F.End(); // $done
    return;
  }
  if (!CanSinkSnapshotLocationToLocalFastMem(Context, Kind)) {
    EmitSnapshotLocation(Context);
  }
#endif
  if (Context.SystemImports != nullptr && Context.SystemImports->DirectFlatGuestMemory) {
    // Direct flat Wasm64 linear memory load (address i64 is already on the stack).
    switch (Width) {
    case 1: Require(Context.Function.I64Load8U(FlatOffset, 0), "Wasm64 flat load8"); break;
    case 2: Require(Context.Function.I64Load16U(FlatOffset, 0), "Wasm64 flat load16"); break;
    case 4: Require(Context.Function.I64Load32U(FlatOffset, 0), "Wasm64 flat load32"); break;
    case 8: Require(Context.Function.I64Load(FlatOffset, 0), "Wasm64 flat load64"); break;
    default: Require(false, "Wasm64 unsupported scalar load width {}", Width); break;
    }
    return;
  }
  if (FlatOffset != 0) {
    Context.Function.I64Const(static_cast<int64_t>(FlatOffset));
    Context.Function.I64Add();
  }
  const uint32_t Import = RequireImport(Context.SystemImports, &WasmSystemImports::MemoryLoad, "guest scalar load");
#if defined(WAFEX_SNAPSHOT_COMPILER)
  if (isolated_rmw()) {
    auto& F = Context.Function;
    F.LocalSet(WasmScratchLocal0);
    F.LocalGet(WasmStateParameter);
    F.LocalGet(WasmScratchLocal0);
    Require(F.I64Store(SnapshotRmwAddress), "snapshot RMW load address");
    F.LocalGet(WasmScratchLocal0);
  }
#endif

  // The address is already on the stack.
  Context.Function.LocalGet(WasmStateParameter);
#if defined(WAFEX_SNAPSHOT_COMPILER)
  if (EmitFastMemMemoryCallMaybeSinkLoc(Context, Kind, Import)) {
#else
  WasmFastMemKind Kind = WasmFastMemKind::Load64;
  switch (Width) {
  case 1: Kind = WasmFastMemKind::Load8; break;
  case 2: Kind = WasmFastMemKind::Load16; break;
  case 4: Kind = WasmFastMemKind::Load32; break;
  case 8: Kind = WasmFastMemKind::Load64; break;
  default: Require(false, "Wasm64 unsupported scalar load width {}", Width); break;
  }
  if (Context.EmitFastMemMemoryCall(Kind, Import)) {
#endif
    // FastMem load helpers return (val: i64, fault: i32) with fault=0 on hits,
    // avoiding both a frame FaultFlag load and a local spill on every guest load.
    EmitMemoryFaultIfOnStack(Context, true, EmitFaultState, true);
    return;
  }
  Context.Function.I32Const(static_cast<int32_t>(Width));
  Context.CallImport(Import);
  Context.Function.LocalSet(WasmMemoryResultLocal);
  EmitMemoryFaultCheck(Context, true, EmitFaultState, true);
  Context.Function.LocalGet(WasmMemoryResultLocal);
}

void EmitGuestMemoryStore(LoweringContext& Context, IR::OpSize Size, GuestMemoryFaultEmitter EmitFaultState, uint32_t FlatOffset, bool AllowInlineTLB) {
  // H2-w398: Unconditionally consume single-use coalesced hint so fallback paths never leak it.
  const auto SpanHint = Context.ActiveCoalescedSpan;
  Context.ActiveCoalescedSpan.Clear();
  (void)SpanHint;
  const uint32_t Width = ScalarSize(Size);
#if defined(WAFEX_SNAPSHOT_COMPILER)
  WasmFastMemKind Kind = WasmFastMemKind::Store64;
  switch (Width) {
  case 1: Kind = WasmFastMemKind::Store8; break;
  case 2: Kind = WasmFastMemKind::Store16; break;
  case 4: Kind = WasmFastMemKind::Store32; break;
  case 8: Kind = WasmFastMemKind::Store64; break;
  default: Require(false, "Wasm64 unsupported scalar store width {}", Width); break;
  }
  if (CanUseInlineExternalTLB(Context, EmitFaultState, FlatOffset, AllowInlineTLB, Kind)) {
    // H2-w387: Single-use coalesced same-page write fast path (strictly IsLoad==false;
    // ProvenReadPageSpan NEVER satisfies a write).
    if (SpanHint.BaseLocal != UINT32_MAX && !SpanHint.IsLoad &&
        Context.TryMatchProvenPageSpan(false, SpanHint.BaseLocal, SpanHint.Offset, Width)) {
      auto& F = Context.Function;
      F.LocalSet(WasmMemFastValLocal); // save val
      F.Drop(); // discard pre-computed addr; reuse verified BaseLocal + Offset + MruWriteDeltaLocal
      Require(TryEmitCoalescedSamePageAddr(Context, false, SpanHint.BaseLocal, SpanHint.Offset, Width), "coalesced write addr");
      F.LocalGet(WasmMemFastValLocal);
      const bool IsW32 = Context.SystemImports != nullptr && Context.SystemImports->UseMem32Table32;
      if (IsW32) {
        F.SetAddressMode(CodeEmitter::ModuleConfig {CodeEmitter::TableIndexWidth::I32, CodeEmitter::MemoryAddressWidth::I64});
      }
      switch (Width) {
      case 1: Require(F.I64Store8(0, 0), "coalesced store8"); break;
      case 2: Require(F.I64Store16(0, 0), "coalesced store16"); break;
      case 4: Require(F.I64Store32(0, 0), "coalesced store32"); break;
      case 8: Require(F.I64Store(0, 0), "coalesced store64"); break;
      }
      if (IsW32) {
        F.SetAddressMode(CodeEmitter::ModuleConfig {CodeEmitter::TableIndexWidth::I32, CodeEmitter::MemoryAddressWidth::I32});
      }
      return;
    }
    const uint32_t Import = RequireImport(Context.SystemImports, &WasmSystemImports::MemoryStore, "guest scalar store");
    auto& F = Context.Function;
    F.LocalSet(WasmMemFastValLocal); // val
    F.LocalSet(WasmMemFastAddrLocal);     // addr
    F.Block(); // $done
      F.Block(); // $miss
        const bool AddrIsI32 = EmitInlineTLBCheckToMiss(Context, Width, false);
        F.LocalGet(WasmMemFastValLocal);
        if (AddrIsI32) {
          F.SetAddressMode(CodeEmitter::ModuleConfig {
              CodeEmitter::TableIndexWidth::I32,
              CodeEmitter::MemoryAddressWidth::I64});
        }
        switch (Width) {
        case 1: Require(F.I64Store8(0, 0), "inline TLB store8"); break;
        case 2: Require(F.I64Store16(0, 0), "inline TLB store16"); break;
        case 4: Require(F.I64Store32(0, 0), "inline TLB store32"); break;
        case 8: Require(F.I64Store(0, 0), "inline TLB store64"); break;
        }
        if (AddrIsI32) {
          F.SetAddressMode(CodeEmitter::ModuleConfig {
              CodeEmitter::TableIndexWidth::I32,
              CodeEmitter::MemoryAddressWidth::I32});
        }
        Require(F.Br(1), "inline TLB store done");
      F.End(); // $miss
      if (!CanSinkSnapshotLocationToLocalFastMem(Context, Kind)) {
        EmitSnapshotLocation(Context, false);
      }
      F.LocalGet(WasmMemFastAddrLocal);
      F.LocalGet(WasmMemFastValLocal);
      F.LocalGet(WasmStateParameter);
      Require(EmitFastMemMemoryCallMaybeSinkLoc(Context, Kind, Import), "inline TLB miss requires FastMem store");
      EmitMemoryFaultIfOnStack(Context, true, EmitFaultState, true);
    F.End(); // $done
    return;
  }
  if (!CanSinkSnapshotLocationToLocalFastMem(Context, Kind)) {
    EmitSnapshotLocation(Context);
  }
#endif
  if (Context.SystemImports != nullptr && Context.SystemImports->DirectFlatGuestMemory) {
    // Direct flat Wasm64 linear memory store ([address: i64, value: i64] on stack).
    switch (Width) {
    case 1: Require(Context.Function.I64Store8(FlatOffset, 0), "Wasm64 flat store8"); break;
    case 2: Require(Context.Function.I64Store16(FlatOffset, 0), "Wasm64 flat store16"); break;
    case 4: Require(Context.Function.I64Store32(FlatOffset, 0), "Wasm64 flat store32"); break;
    case 8: Require(Context.Function.I64Store(FlatOffset, 0), "Wasm64 flat store64"); break;
    default: Require(false, "Wasm64 unsupported scalar store width {}", Width); break;
    }
    return;
  }
  Require(FlatOffset == 0, "Wasm64 non-flat guest store requires FlatOffset == 0");
  const uint32_t Import = RequireImport(Context.SystemImports, &WasmSystemImports::MemoryStore, "guest scalar store");
#if defined(WAFEX_SNAPSHOT_COMPILER)
  if (isolated_rmw()) {
    // FEX may fold an offset into only one of the two memory ops. Compare
    // the actual effective addresses before the store, not their SSA IDs.
    auto& F = Context.Function;
    F.LocalSet(WasmScratchLocal1);
    F.LocalTee(WasmScratchLocal0);
    F.LocalGet(WasmStateParameter);
    Require(F.I64Load(SnapshotRmwAddress), "snapshot RMW store address");
    F.I64Ne();
    F.IfUnlikely();
    F.Unreachable();
    F.End();
    F.LocalGet(WasmScratchLocal0);
    F.LocalGet(WasmScratchLocal1);
  }
  if (isolated_split_store() && Width == 8) {
    // FSTPT splits an 80-bit store into 8B + 2B StoreMem ops. Save the exact
    // 64-bit base address (the frontend can compute the 2B upper-lane address
    // with 32-bit Add, truncating high address bits on x86-64 stacks) and probe
    // write permission for the full 10-byte span before mutating [addr, addr+8).
    auto& F = Context.Function;
    F.LocalSet(WasmScratchLocal1);
    F.LocalTee(WasmScratchLocal0);
    F.LocalGet(WasmStateParameter);
    F.LocalGet(WasmScratchLocal0);
    Require(F.I64Store(SnapshotRmwAddress), "snapshot split store base");
    F.I64Const(0);
    F.LocalGet(WasmStateParameter);
    F.I32Const(10);
    Context.CallImport(Import);
    EmitMemoryFaultCheck(Context, true, EmitFaultState, true);
    F.LocalGet(WasmScratchLocal0);
    F.LocalGet(WasmScratchLocal1);
  }
  if (isolated_split_store() && Width == 2) {
    // Use the saved full 64-bit base + 8 instead of a 32-bit-truncated address.
    auto& F = Context.Function;
    F.LocalSet(WasmScratchLocal1);
    F.Drop();
    F.LocalGet(WasmStateParameter);
    Require(F.I64Load(SnapshotRmwAddress), "snapshot split store base");
    F.I64Const(8);
    F.I64Add();
    F.LocalGet(WasmScratchLocal1);
  }
#endif

  // The address and value are already on the stack.
  Context.Function.LocalGet(WasmStateParameter);
#if defined(WAFEX_SNAPSHOT_COMPILER)
  if (EmitFastMemMemoryCallMaybeSinkLoc(Context, Kind, Import)) {
#else
  WasmFastMemKind Kind = WasmFastMemKind::Store64;
  switch (Width) {
  case 1: Kind = WasmFastMemKind::Store8; break;
  case 2: Kind = WasmFastMemKind::Store16; break;
  case 4: Kind = WasmFastMemKind::Store32; break;
  case 8: Kind = WasmFastMemKind::Store64; break;
  default: Require(false, "Wasm64 unsupported scalar store width {}", Width); break;
  }
  if (Context.EmitFastMemMemoryCall(Kind, Import)) {
#endif
    EmitMemoryFaultIfOnStack(Context, true, EmitFaultState, true);
    return;
  }
  Context.Function.I32Const(static_cast<int32_t>(Width));
  Context.CallImport(Import);
  EmitMemoryFaultCheck(Context, true, EmitFaultState, true);
}

void EmitGuestMemoryVectorLoad(LoweringContext& Context, IR::OpSize Size, uint32_t FlatOffset, bool AllowInlineTLB) {
  // H2-w398: Unconditionally consume single-use coalesced hint (even for Width != 16 / fallback).
  const auto SpanHint = Context.ActiveCoalescedSpan;
  Context.ActiveCoalescedSpan.Clear();
  (void)SpanHint;
  const uint32_t Width = VectorSizeBytes(Size);
  if (Context.SystemImports != nullptr && Context.SystemImports->DirectFlatGuestMemory) {
    if (Width == 4) {
      Require(Context.Function.V128Load32Zero(FlatOffset, 0), "Wasm64 flat vector load32_zero");
    } else if (Width == 8) {
      Require(Context.Function.V128Load64Zero(FlatOffset, 0), "Wasm64 flat vector load64_zero");
    } else if (Width < 16) {
      EmitGuestMemoryLoad(Context, Size, {}, FlatOffset);
      // Z2-w295: Zero upper 64-bit lane via splat+const(0)+replace_lane(1) (-14 B, zero scratch local).
      Context.Function.I64x2Splat();
      Context.Function.I64Const(0);
      Require(Context.Function.I64x2ReplaceLane(1), "Wasm64 could not zero-extend flat narrow vector load");
    } else {
      Require(Context.Function.V128Load(FlatOffset, 0), "Wasm64 flat vector load128");
    }
    return;
  }
  if (FlatOffset != 0) {
    Context.Function.I64Const(static_cast<int64_t>(FlatOffset));
    Context.Function.I64Add();
  }
  if (Width < 16 && Context.FastMem != nullptr && Context.SystemImports != nullptr &&
      Context.SystemImports->MemoryLoad.has_value()) {
    EmitGuestMemoryLoad(Context, Size, {});
    // Z2-w295: Zero upper 64-bit lane via splat+const(0)+replace_lane(1) (-14 B, zero scratch local).
    Context.Function.I64x2Splat();
    Context.Function.I64Const(0);
    Require(Context.Function.I64x2ReplaceLane(1), "Wasm64 could not zero-extend a narrow guest vector load");
    return;
  }

  const uint32_t Import = RequireImport(Context.SystemImports, &WasmSystemImports::MemoryLoadVector, "guest vector load");
#if defined(WAFEX_SNAPSHOT_COMPILER)
  if (Width == 16 && CanUseInlineExternalTLB(Context, {}, 0, AllowInlineTLB, WasmFastMemKind::Load128)) {
    if (SpanHint.BaseLocal != UINT32_MAX && SpanHint.IsLoad &&
        Context.TryMatchProvenPageSpan(true, SpanHint.BaseLocal, SpanHint.Offset, 16u)) {
      auto& F = Context.Function;
      F.Drop();
      Require(TryEmitCoalescedSamePageAddr(Context, true, SpanHint.BaseLocal, SpanHint.Offset, 16u), "coalesced vec load128 addr");
      const bool IsW32 = Context.SystemImports != nullptr && Context.SystemImports->UseMem32Table32;
      if (IsW32) {
        F.SetAddressMode(CodeEmitter::ModuleConfig {CodeEmitter::TableIndexWidth::I32, CodeEmitter::MemoryAddressWidth::I64});
      }
      Require(F.V128Load(0, 0), "coalesced vec load128");
      if (IsW32) {
        F.SetAddressMode(CodeEmitter::ModuleConfig {CodeEmitter::TableIndexWidth::I32, CodeEmitter::MemoryAddressWidth::I32});
      }
      return;
    }
    auto& F = Context.Function;
    F.LocalSet(WasmMemFastAddrLocal); // addr
    F.Block(CodeEmitter::ValType::V128); // $done: returns loaded v128
      F.Block(); // $miss
        const bool AddrIsI32 = EmitInlineTLBCheckToMiss(Context, 16, true);
        if (AddrIsI32) {
          F.SetAddressMode(CodeEmitter::ModuleConfig {
              CodeEmitter::TableIndexWidth::I32,
              CodeEmitter::MemoryAddressWidth::I64});
        }
        Require(F.V128Load(0, 0), "inline TLB vector load128");
        if (AddrIsI32) {
          F.SetAddressMode(CodeEmitter::ModuleConfig {
              CodeEmitter::TableIndexWidth::I32,
              CodeEmitter::MemoryAddressWidth::I32});
        }
        Require(F.Br(1), "inline TLB vector load128 done");
      F.End(); // $miss
      if (!CanSinkSnapshotLocationToLocalFastMem(Context, WasmFastMemKind::Load128)) {
        EmitSnapshotLocation(Context, false);
      }
      F.LocalGet(WasmMemFastAddrLocal);
      F.LocalGet(WasmStateParameter);
      Require(EmitFastMemMemoryCallMaybeSinkLoc(Context, WasmFastMemKind::Load128, Import), "inline TLB miss requires FastMem load128");
      EmitMemoryFaultIfOnStack(Context, true, {}, true);
    F.End(); // $done
    return;
  }
  if (!(Width == 16 && CanSinkSnapshotLocationToLocalFastMem(Context, WasmFastMemKind::Load128))) {
    EmitSnapshotLocation(Context);
  }
#endif

  Context.Function.LocalGet(WasmStateParameter);
#if defined(WAFEX_SNAPSHOT_COMPILER)
  if (Width == 16 && EmitFastMemMemoryCallMaybeSinkLoc(Context, WasmFastMemKind::Load128, Import)) {
#else
  if (Width == 16 && Context.EmitFastMemMemoryCall(WasmFastMemKind::Load128, Import)) {
#endif
    EmitMemoryFaultIfOnStack(Context, true, {}, true);
    return;
  }
  Context.Function.I32Const(static_cast<int32_t>(Width));
  Context.CallImport(Import);
  Context.Function.LocalSet(WasmMemoryVectorLocal);
  EmitMemoryFaultCheck(Context, true, {}, true);
  Context.Function.LocalGet(WasmMemoryVectorLocal);
}

void EmitGuestMemoryVectorStore(LoweringContext& Context, IR::OpSize Size, uint32_t FlatOffset, bool AllowInlineTLB) {
  // H2-w398: Unconditionally consume single-use coalesced hint (even for Width != 16 / fallback).
  const auto SpanHint = Context.ActiveCoalescedSpan;
  Context.ActiveCoalescedSpan.Clear();
  (void)SpanHint;
  const uint32_t Width = VectorSizeBytes(Size);
  if (Context.SystemImports != nullptr && Context.SystemImports->DirectFlatGuestMemory) {
    switch (Width) {
    case 1: Require(Context.Function.V128Store8Lane(FlatOffset, 0, 0), "Wasm64 flat vector store8_lane"); break;
    case 2: Require(Context.Function.V128Store16Lane(FlatOffset, 0, 0), "Wasm64 flat vector store16_lane"); break;
    case 4: Require(Context.Function.V128Store32Lane(FlatOffset, 0, 0), "Wasm64 flat vector store32_lane"); break;
    case 8: Require(Context.Function.V128Store64Lane(FlatOffset, 0, 0), "Wasm64 flat vector store64_lane"); break;
    case 16: Require(Context.Function.V128Store(FlatOffset, 0), "Wasm64 flat vector store128"); break;
    default: Require(false, "Wasm64 unsupported flat vector store width {}", Width); break;
    }
    return;
  }
  Require(FlatOffset == 0, "Wasm64 non-flat guest vector store requires FlatOffset == 0");
  if (Width < 16 && Context.FastMem != nullptr && Context.SystemImports != nullptr &&
      Context.SystemImports->MemoryStore.has_value()) {
    Require(Context.Function.I64x2ExtractLane(0), "Wasm64 could not extract a narrow guest vector store value");
    EmitGuestMemoryStore(Context, Size, {});
    return;
  }

  const uint32_t Import = RequireImport(Context.SystemImports, &WasmSystemImports::MemoryStoreVector, "guest vector store");
#if defined(WAFEX_SNAPSHOT_COMPILER)
  if (Width == 16 && CanUseInlineExternalTLB(Context, {}, 0, AllowInlineTLB, WasmFastMemKind::Store128)) {
    if (SpanHint.BaseLocal != UINT32_MAX && !SpanHint.IsLoad &&
        Context.TryMatchProvenPageSpan(false, SpanHint.BaseLocal, SpanHint.Offset, 16u)) {
      auto& F = Context.Function;
      F.LocalSet(WasmMemFastVecLocal);
      F.Drop();
      Require(TryEmitCoalescedSamePageAddr(Context, false, SpanHint.BaseLocal, SpanHint.Offset, 16u), "coalesced vec store128 addr");
      F.LocalGet(WasmMemFastVecLocal);
      const bool IsW32 = Context.SystemImports != nullptr && Context.SystemImports->UseMem32Table32;
      if (IsW32) {
        F.SetAddressMode(CodeEmitter::ModuleConfig {CodeEmitter::TableIndexWidth::I32, CodeEmitter::MemoryAddressWidth::I64});
      }
      Require(F.V128Store(0, 0), "coalesced vec store128");
      if (IsW32) {
        F.SetAddressMode(CodeEmitter::ModuleConfig {CodeEmitter::TableIndexWidth::I32, CodeEmitter::MemoryAddressWidth::I32});
      }
      return;
    }
    auto& F = Context.Function;
    F.LocalSet(WasmMemFastVecLocal); // val (v128)
    F.LocalSet(WasmMemFastAddrLocal);    // addr
    F.Block(); // $done
      F.Block(); // $miss
        const bool AddrIsI32 = EmitInlineTLBCheckToMiss(Context, 16, false);
        F.LocalGet(WasmMemFastVecLocal);
        if (AddrIsI32) {
          F.SetAddressMode(CodeEmitter::ModuleConfig {
              CodeEmitter::TableIndexWidth::I32,
              CodeEmitter::MemoryAddressWidth::I64});
        }
        Require(F.V128Store(0, 0), "inline TLB vector store128");
        if (AddrIsI32) {
          F.SetAddressMode(CodeEmitter::ModuleConfig {
              CodeEmitter::TableIndexWidth::I32,
              CodeEmitter::MemoryAddressWidth::I32});
        }
        Require(F.Br(1), "inline TLB vector store128 done");
      F.End(); // $miss
      if (!CanSinkSnapshotLocationToLocalFastMem(Context, WasmFastMemKind::Store128)) {
        EmitSnapshotLocation(Context, false);
      }
      F.LocalGet(WasmMemFastAddrLocal);
      F.LocalGet(WasmMemFastVecLocal);
      F.LocalGet(WasmStateParameter);
      Require(EmitFastMemMemoryCallMaybeSinkLoc(Context, WasmFastMemKind::Store128, Import), "inline TLB miss requires FastMem store128");
      EmitMemoryFaultIfOnStack(Context, true, {}, true);
    F.End(); // $done
    return;
  }
  if (!(Width == 16 && CanSinkSnapshotLocationToLocalFastMem(Context, WasmFastMemKind::Store128))) {
    EmitSnapshotLocation(Context);
  }
#endif

  Context.Function.LocalGet(WasmStateParameter);
#if defined(WAFEX_SNAPSHOT_COMPILER)
  if (Width == 16 && EmitFastMemMemoryCallMaybeSinkLoc(Context, WasmFastMemKind::Store128, Import)) {
#else
  if (Width == 16 && Context.EmitFastMemMemoryCall(WasmFastMemKind::Store128, Import)) {
#endif
    EmitMemoryFaultIfOnStack(Context, true, {}, true);
    return;
  }
  Context.Function.I32Const(static_cast<int32_t>(Width));
  Context.CallImport(Import);
  EmitMemoryFaultCheck(Context, true, {}, true);
}

void EmitWideStoreSpanPreProbe(LoweringContext& Context, uint32_t SpanWidth) {
#if defined(WAFEX_SNAPSHOT_COMPILER)
  const bool MTrack = Context.SystemImports != nullptr &&
                      Context.SystemImports->ExternalMMMTrackEnabled;
  if ((SpanWidth <= 8 && !MTrack) || SpanWidth > 1024 ||
      Context.SystemImports == nullptr ||
      Context.SystemImports->DirectFlatGuestMemory ||
      !Context.SystemImports->MemoryStore.has_value()) {
    Context.Function.Drop();
    return;
  }
  auto& F = Context.Function;
  // In MTrack codegen, a guest instruction may lower to several host stores.
  // Preflight the complete span even when it stays on one page so a guarded
  // write cannot commit its first fragment and exit before the remaining ones.
  if (MTrack) {
    F.LocalSet(WasmMemFastAddrLocal);
    if (SpanWidth <= 8) {
      // StoreSlow recognizes widths above 8 as zero-write probes. Widen a
      // short span to 9 bytes and shift the probe left when it fits on the
      // same page, avoiding an unnecessary next-page lookup.
      const uint32_t Padding = 9u - SpanWidth;
      F.LocalGet(WasmMemFastAddrLocal);
      F.I64Const(4095);
      F.I64And();
      F.I64Const(static_cast<int64_t>(Padding));
      F.I64LtU();
      F.If();
        F.LocalGet(WasmMemFastAddrLocal);
        F.I64Const(~4095LL);
        F.I64And();
      F.Else();
        F.LocalGet(WasmMemFastAddrLocal);
        F.I64Const(static_cast<int64_t>(Padding));
        F.I64Sub();
      F.End();
      F.I64Const(9);
    } else {
      F.LocalGet(WasmMemFastAddrLocal);
      F.I64Const(static_cast<int64_t>(SpanWidth));
    }
    EmitWideStoreSpanPreProbeDynamic(Context);
    return;
  } else {
    // The ordinary path only needs the extra check when the span crosses a
    // 4 KiB boundary. Keep its emitted bytes unchanged while MTrack is off.
    F.LocalTee(WasmMemFastAddrLocal);
    F.I64Const(4095);
    F.I64And();
    F.I64Const(static_cast<int64_t>(4096u - SpanWidth));
    F.I64GtU();
    F.IfUnlikely();
  }
  EmitSnapshotLocation(Context, false);
  F.LocalGet(WasmMemFastAddrLocal);
  F.I64Const(0);
  F.LocalGet(WasmStateParameter);
  F.I32Const(static_cast<int32_t>(SpanWidth));
  Context.CallImport(*Context.SystemImports->MemoryStore);
  EmitMemoryFaultCheck(Context, true, {}, true);
  F.End();
#else
  (void)SpanWidth;
  Context.Function.Drop();
#endif
}

void EmitWideStoreSpanPreProbeDynamic(LoweringContext& Context) {
#if defined(WAFEX_SNAPSHOT_COMPILER)
  // Stack holds [EffectiveStartAddr (i64), SpanWidth (i64)].
  if (Context.SystemImports == nullptr ||
      Context.SystemImports->DirectFlatGuestMemory ||
      !Context.SystemImports->MemoryStore.has_value()) {
    Context.Function.Drop();
    Context.Function.Drop();
    return;
  }
  auto& F = Context.Function;
  F.LocalSet(WasmMemFastValLocal);
  F.LocalSet(WasmMemFastAddrLocal);
  F.LocalGet(WasmMemFastValLocal);
  F.I64Const(8);
  F.I64GtU();
  F.LocalGet(WasmMemFastValLocal);
  F.I64Const(1024);
  F.I64LeU();
  F.I32And();
  F.IfUnlikely();
  EmitSnapshotLocation(Context, false);
  F.LocalGet(WasmMemFastAddrLocal);
  F.I64Const(0);
  F.LocalGet(WasmStateParameter);
  F.LocalGet(WasmMemFastValLocal);
  F.I32WrapI64();
  Context.CallImport(*Context.SystemImports->MemoryStore);
  EmitMemoryFaultCheck(Context, true, {}, true);
  F.End();
#else
  Context.Function.Drop();
  Context.Function.Drop();
#endif
}

void EmitGuestMemoryAtomic(LoweringContext& Context, IR::OpSize Size, WasmGuestAtomicOperation Operation) {
#if defined(WAFEX_SNAPSHOT_COMPILER)
  EmitSnapshotLocation(Context);
#endif
  const uint32_t Width = ScalarSize(Size);
  if (Context.SystemImports != nullptr && Context.SystemImports->DirectFlatGuestMemory &&
      Operation != WasmGuestAtomicOperation::Negate) {
    auto& Function = Context.Function;
    // Stack holds [address, value, expected].
    if (Operation == WasmGuestAtomicOperation::CompareExchange) {
      // Wasm atomic cmpxchg expects [address, expected, value].
      Function.LocalSet(WasmScratchLocal2);
      Function.LocalSet(WasmScratchLocal1);
      Function.LocalGet(WasmScratchLocal2);
      Function.LocalGet(WasmScratchLocal1);
      switch (Width) {
      case 1: Require(Function.I64AtomicRmw8CmpxchgU(0), "Wasm64 flat atomic cmpxchg8"); break;
      case 2: Require(Function.I64AtomicRmw16CmpxchgU(0), "Wasm64 flat atomic cmpxchg16"); break;
      case 4: Require(Function.I64AtomicRmw32CmpxchgU(0), "Wasm64 flat atomic cmpxchg32"); break;
      case 8: Require(Function.I64AtomicRmwCmpxchg(0), "Wasm64 flat atomic cmpxchg64"); break;
      }
    } else {
      // Non-cmpxchg Wasm atomic RMW consumes [address, value] directly; drop unused expected.
      Function.Drop();
      if (Operation == WasmGuestAtomicOperation::Clear) {
        Function.I64Const(-1);
        Function.I64Xor();
      }
      switch (Operation) {
      case WasmGuestAtomicOperation::Swap:
        switch (Width) {
        case 1: Require(Function.I64AtomicRmw8SwapU(0), "Wasm64 flat atomic swap8"); break;
        case 2: Require(Function.I64AtomicRmw16SwapU(0), "Wasm64 flat atomic swap16"); break;
        case 4: Require(Function.I64AtomicRmw32SwapU(0), "Wasm64 flat atomic swap32"); break;
        case 8: Require(Function.I64AtomicRmwSwap(0), "Wasm64 flat atomic swap64"); break;
        }
        break;
      case WasmGuestAtomicOperation::Add:
        switch (Width) {
        case 1: Require(Function.I64AtomicRmw8AddU(0), "Wasm64 flat atomic add8"); break;
        case 2: Require(Function.I64AtomicRmw16AddU(0), "Wasm64 flat atomic add16"); break;
        case 4: Require(Function.I64AtomicRmw32AddU(0), "Wasm64 flat atomic add32"); break;
        case 8: Require(Function.I64AtomicRmwAdd(0), "Wasm64 flat atomic add64"); break;
        }
        break;
      case WasmGuestAtomicOperation::Subtract:
        switch (Width) {
        case 1: Require(Function.I64AtomicRmw8SubU(0), "Wasm64 flat atomic sub8"); break;
        case 2: Require(Function.I64AtomicRmw16SubU(0), "Wasm64 flat atomic sub16"); break;
        case 4: Require(Function.I64AtomicRmw32SubU(0), "Wasm64 flat atomic sub32"); break;
        case 8: Require(Function.I64AtomicRmwSub(0), "Wasm64 flat atomic sub64"); break;
        }
        break;
      case WasmGuestAtomicOperation::And:
      case WasmGuestAtomicOperation::Clear:
        switch (Width) {
        case 1: Require(Function.I64AtomicRmw8AndU(0), "Wasm64 flat atomic and8"); break;
        case 2: Require(Function.I64AtomicRmw16AndU(0), "Wasm64 flat atomic and16"); break;
        case 4: Require(Function.I64AtomicRmw32AndU(0), "Wasm64 flat atomic and32"); break;
        case 8: Require(Function.I64AtomicRmwAnd(0), "Wasm64 flat atomic and64"); break;
        }
        break;
      case WasmGuestAtomicOperation::Or:
        switch (Width) {
        case 1: Require(Function.I64AtomicRmw8OrU(0), "Wasm64 flat atomic or8"); break;
        case 2: Require(Function.I64AtomicRmw16OrU(0), "Wasm64 flat atomic or16"); break;
        case 4: Require(Function.I64AtomicRmw32OrU(0), "Wasm64 flat atomic or32"); break;
        case 8: Require(Function.I64AtomicRmwOr(0), "Wasm64 flat atomic or64"); break;
        }
        break;
      case WasmGuestAtomicOperation::Xor:
        switch (Width) {
        case 1: Require(Function.I64AtomicRmw8XorU(0), "Wasm64 flat atomic xor8"); break;
        case 2: Require(Function.I64AtomicRmw16XorU(0), "Wasm64 flat atomic xor16"); break;
        case 4: Require(Function.I64AtomicRmw32XorU(0), "Wasm64 flat atomic xor32"); break;
        case 8: Require(Function.I64AtomicRmwXor(0), "Wasm64 flat atomic xor64"); break;
        }
        break;
      default:
        break;
      }
    }
    return;
  }
  const uint32_t Import = RequireImport(Context.SystemImports, &WasmSystemImports::MemoryAtomic, "guest scalar atomic");

  if (Context.GuestAddressSize == IR::OpSize::i64Bit && Context.HasHoistedPageCache &&
      Context.FastMem != nullptr && Operation != WasmGuestAtomicOperation::Negate &&
      !(Context.SystemImports != nullptr && Context.SystemImports->ExternalMMMTrackEnabled)) {
    auto& Function = Context.Function;
    // The stack holds (address, value, expected). Save into scratch locals so
    // the inline PageCache fast path can execute native Wasm atomics directly.
    Function.LocalSet(WasmScratchLocal2);
    Function.LocalSet(WasmScratchLocal1);
    Function.LocalSet(WasmScratchLocal0);

    constexpr uint64_t GuestPageSize = FEXCore::Utils::FEX_PAGE_SIZE;
    if (Width > 1) {
      Function.I64Const(0);
      Function.LocalSet(WasmArithmeticResultLocal);
      Function.LocalGet(WasmScratchLocal0);
      Function.I64Const(static_cast<int64_t>(Width - 1));
      Function.I64And();
      Function.I64Eqz();
      Function.IfLikely();
      Function.LocalGet(WasmScratchLocal0);
      Function.I64Const(static_cast<int64_t>(GuestPageSize - Width));
      Function.LocalGet(WasmPageCacheLocal);
      Function.LocalGet(WasmMemorySeqReadTagLocal);
      Context.FastMem->EmitCall(Function, WasmFastMemKind::ProbeWriteSpan, 0);
      Function.LocalSet(WasmArithmeticResultLocal);
      Function.End();
      Function.LocalGet(WasmArithmeticResultLocal);
    } else {
      Function.LocalGet(WasmScratchLocal0);
      Function.I64Const(static_cast<int64_t>(GuestPageSize - 1));
      Function.LocalGet(WasmPageCacheLocal);
      Function.LocalGet(WasmMemorySeqReadTagLocal);
      Context.FastMem->EmitCall(Function, WasmFastMemKind::ProbeWriteSpan, 0);
      Function.LocalTee(WasmArithmeticResultLocal);
    }

    Function.I64Eqz();
    Function.I32Eqz();
    Function.IfLikely();
    Function.LocalGet(WasmArithmeticResultLocal);
    if (Operation == WasmGuestAtomicOperation::CompareExchange) {
      Function.LocalGet(WasmScratchLocal2);
      Function.LocalGet(WasmScratchLocal1);
      switch (Width) {
      case 1: Require(Function.I64AtomicRmw8CmpxchgU(0), "Wasm64 atomic cmpxchg8"); break;
      case 2: Require(Function.I64AtomicRmw16CmpxchgU(0), "Wasm64 atomic cmpxchg16"); break;
      case 4: Require(Function.I64AtomicRmw32CmpxchgU(0), "Wasm64 atomic cmpxchg32"); break;
      case 8: Require(Function.I64AtomicRmwCmpxchg(0), "Wasm64 atomic cmpxchg64"); break;
      }
    } else {
      Function.LocalGet(WasmScratchLocal1);
      if (Operation == WasmGuestAtomicOperation::Clear) {
        Function.I64Const(-1);
        Function.I64Xor();
      }
      switch (Operation) {
      case WasmGuestAtomicOperation::Swap:
        switch (Width) {
        case 1: Require(Function.I64AtomicRmw8SwapU(0), "Wasm64 atomic swap8"); break;
        case 2: Require(Function.I64AtomicRmw16SwapU(0), "Wasm64 atomic swap16"); break;
        case 4: Require(Function.I64AtomicRmw32SwapU(0), "Wasm64 atomic swap32"); break;
        case 8: Require(Function.I64AtomicRmwSwap(0), "Wasm64 atomic swap64"); break;
        }
        break;
      case WasmGuestAtomicOperation::Add:
        switch (Width) {
        case 1: Require(Function.I64AtomicRmw8AddU(0), "Wasm64 atomic add8"); break;
        case 2: Require(Function.I64AtomicRmw16AddU(0), "Wasm64 atomic add16"); break;
        case 4: Require(Function.I64AtomicRmw32AddU(0), "Wasm64 atomic add32"); break;
        case 8: Require(Function.I64AtomicRmwAdd(0), "Wasm64 atomic add64"); break;
        }
        break;
      case WasmGuestAtomicOperation::Subtract:
        switch (Width) {
        case 1: Require(Function.I64AtomicRmw8SubU(0), "Wasm64 atomic sub8"); break;
        case 2: Require(Function.I64AtomicRmw16SubU(0), "Wasm64 atomic sub16"); break;
        case 4: Require(Function.I64AtomicRmw32SubU(0), "Wasm64 atomic sub32"); break;
        case 8: Require(Function.I64AtomicRmwSub(0), "Wasm64 atomic sub64"); break;
        }
        break;
      case WasmGuestAtomicOperation::And:
      case WasmGuestAtomicOperation::Clear:
        switch (Width) {
        case 1: Require(Function.I64AtomicRmw8AndU(0), "Wasm64 atomic and8"); break;
        case 2: Require(Function.I64AtomicRmw16AndU(0), "Wasm64 atomic and16"); break;
        case 4: Require(Function.I64AtomicRmw32AndU(0), "Wasm64 atomic and32"); break;
        case 8: Require(Function.I64AtomicRmwAnd(0), "Wasm64 atomic and64"); break;
        }
        break;
      case WasmGuestAtomicOperation::Or:
        switch (Width) {
        case 1: Require(Function.I64AtomicRmw8OrU(0), "Wasm64 atomic or8"); break;
        case 2: Require(Function.I64AtomicRmw16OrU(0), "Wasm64 atomic or16"); break;
        case 4: Require(Function.I64AtomicRmw32OrU(0), "Wasm64 atomic or32"); break;
        case 8: Require(Function.I64AtomicRmwOr(0), "Wasm64 atomic or64"); break;
        }
        break;
      case WasmGuestAtomicOperation::Xor:
        switch (Width) {
        case 1: Require(Function.I64AtomicRmw8XorU(0), "Wasm64 atomic xor8"); break;
        case 2: Require(Function.I64AtomicRmw16XorU(0), "Wasm64 atomic xor16"); break;
        case 4: Require(Function.I64AtomicRmw32XorU(0), "Wasm64 atomic xor32"); break;
        case 8: Require(Function.I64AtomicRmwXor(0), "Wasm64 atomic xor64"); break;
        }
        break;
      default:
        break;
      }
    }
    Function.LocalSet(WasmMemoryResultLocal);
    Function.Else();
    Function.LocalGet(WasmScratchLocal0);
    Function.LocalGet(WasmScratchLocal1);
    Function.LocalGet(WasmScratchLocal2);
    Function.LocalGet(WasmStateParameter);
    Function.I32Const(static_cast<int32_t>(Width));
    Function.I32Const(static_cast<int32_t>(Operation));
    Context.CallImport(Import);
    Function.LocalSet(WasmMemoryResultLocal);
    EmitAtomicMemoryFaultCheck(Context);
    Function.End();
    Function.LocalGet(WasmMemoryResultLocal);
    return;
  }

  // The stack holds (address, value, expected). The helper accepts those
  // operands followed by (frame, byte width, operation).
  Context.Function.LocalGet(WasmStateParameter);
  Context.Function.I32Const(static_cast<int32_t>(Width));
  Context.Function.I32Const(static_cast<int32_t>(Operation));
  Context.CallImport(Import);
  Context.Function.LocalSet(WasmMemoryResultLocal);
  EmitAtomicMemoryFaultCheck(Context);
  Context.Function.LocalGet(WasmMemoryResultLocal);
}

void EmitGuestMemoryCAS128(LoweringContext& Context) {
#if defined(WAFEX_SNAPSHOT_COMPILER)
  EmitSnapshotLocation(Context);
#endif
  const uint32_t Import = RequireImport(Context.SystemImports, &WasmSystemImports::MemoryCAS128, "guest 128-bit compare-exchange");

  // The stack holds (address, expected, desired); the helper then receives
  // the frame and returns the previous 128-bit value.
  Context.Function.LocalGet(WasmStateParameter);
  Context.CallImport(Import);
  Context.Function.LocalSet(WasmMemoryVectorLocal);
  EmitMemoryFaultCheck(Context, true, {}, true);
  Context.Function.LocalGet(WasmMemoryVectorLocal);
}
} // namespace FEXCore::CPU::Wasm64
