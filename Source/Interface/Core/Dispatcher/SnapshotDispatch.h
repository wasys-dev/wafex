// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "SnapshotExecutor.h"

// One vCPU, x86-64. Only a single instruction may span two grants.
enum WafexStop { WafexSlice, WafexSyscall, WafexFetchFault, WafexUnsupported, WafexInterrupted,
                 WafexDataFault, WafexException };
struct WafexExceptionInfo {
    uint8_t vector, signal, code;
    uint16_t error;
};
// Physical x87 slots and full two-bit tags. TOP selects the logical ST(0).
// FEX does not maintain the last opcode or data pointer in this profile.
struct WafexX87 {
    uint64_t (*st)[2];
    uint64_t instruction_pointer;
    uint16_t control, status, tag;
};
enum WafexAccess { WafexExecute, WafexRead, WafexWrite, WafexReadWrite };
struct WafexPage {
    void *base; // 4 KiB aligned, null on denial. Valid until return to Linux.
    unsigned present; // From the same lookup, including on protection faults.
    unsigned writable; // Writable executable code requires single stepping.
};
enum WafexInstallStatus { WafexInstalled, WafexNeedPage, WafexRejected };
struct WafexInstallation {
    WafexSnapshotBlock block;
    unsigned count;
};
struct WafexRun {
    uint64_t *gpr;
    uint64_t (*xmm)[2]; // 16 architectural XMM registers in SSE layout.
    uint64_t pc, flags, budget, retired;
    uint64_t fs_base, gs_base;
    uint32_t mxcsr;
    struct WafexX87 x87;
    const volatile uint32_t *irq;
    void *opaque;
    // Check every fetch (including hits) and each cold data page. ReadWrite
    // requires both permissions even for a failing compare-exchange.
    struct WafexPage (*resolve)(void *, uint64_t address, enum WafexAccess, uint64_t rip, unsigned completed);
    // NeedPage installs nothing. Only the dispatcher may resolve another page.
    enum WafexInstallStatus (*install)(uint64_t, const unsigned char *, unsigned,
                                       unsigned limit, struct WafexInstallation *);
    void (*release)(void);
    uint64_t blocks, hits;
    void (*bind_memory)(struct WafexRun *, void *frame);
    uint64_t fault_address, refills;
    enum WafexAccess fault_access;
    unsigned fault_present;
    struct WafexExceptionInfo exception;
};

// Optional snapshot-aware lookup sidecar. It is separate from
// WafexPersistentDispatchHooks so existing hook objects retain their ABI.
// The callback is used only after lookup_block misses, with bytes fetched and
// permission-checked by the dispatcher. Implementations may use their prepared
// PFN/page metadata to rebind an identical read-only block from another ASID.
// The callback is at byte offset 8; hooks_size must cover the callback field
// (12 bytes for wasm32 pointers, 16 bytes for wasm64 pointers). The optional
// rebind counter is separately size-gated by the second size macro below.
#ifdef __cplusplus
#define WAFEX_DISPATCH_ASSERT static_assert
#define WAFEX_DISPATCH_ALIGNAS alignas
#define WAFEX_SNAPSHOT_DISPATCH_NOEXCEPT noexcept
#else
#define WAFEX_DISPATCH_ASSERT _Static_assert
#define WAFEX_DISPATCH_ALIGNAS _Alignas
#define WAFEX_SNAPSHOT_DISPATCH_NOEXCEPT
#endif
typedef int (*WafexSnapshotLookupBlockWithSnapshotFn)(
    void *opaque, uint64_t guest_pc, const unsigned char *snapshot,
    unsigned snapshot_length, unsigned limit, uint64_t *out_handle,
    uint64_t *out_table_slot, WafexSnapshotBlock *out_fn,
    unsigned *out_count, unsigned *out_writable) WAFEX_SNAPSHOT_DISPATCH_NOEXCEPT;

// Optional caller-owned, per-vCPU epoch-keyed resolved tail target cache.
// Keeping this out of static .bss avoids cross-vCPU sharing and keeps the
// Wasm dispatch stack frame under 128 B.
#ifndef WAFEX_RESOLVED_TAIL_CACHE_SIZE
#define WAFEX_RESOLVED_TAIL_CACHE_SIZE 1024u
#endif
WAFEX_DISPATCH_ASSERT(WAFEX_RESOLVED_TAIL_CACHE_SIZE >= 64u &&
                   (WAFEX_RESOLVED_TAIL_CACHE_SIZE &
                    (WAFEX_RESOLVED_TAIL_CACHE_SIZE - 1u)) == 0u,
               "WAFEX_RESOLVED_TAIL_CACHE_SIZE must be a power of two >= 64");
struct WafexResolvedTailEntry {
    uint64_t epoch;
    uint64_t pc;
    uint64_t handle;
    uint64_t table_slot;
    uint32_t count;
    uint32_t mode;
};
struct WafexResolvedTailCache {
    struct WafexResolvedTailEntry mru0;
    struct WafexResolvedTailEntry mru1;
    struct WafexResolvedTailEntry entries[WAFEX_RESOLVED_TAIL_CACHE_SIZE];
};

#define WAFEX_SNAPSHOT_DISPATCH_EXTENDED_SIZE 4192u
#define WAFEX_SNAPSHOT_DISPATCH_MAX_GUEST_BYTES (15u * 64u)
#define WAFEX_SNAPSHOT_DISPATCH_WASM_BUFFER_SIZE 65536u
// CpuStateFrame::Pointers.ExitFunctionLinker (WriterStatePtr), polled inline
// by IRCompiler's EmitPrologueWriterPoll (every budget & 255 == 0) and 0-insn
// REP continuation BBs. Wired to run->irq in dispatch(); 0 when run->irq == NULL.
#define WAFEX_SNAPSHOT_FRAME_EXIT_FUNCTION_LINKER_OFFSET 3272u
#define WAFEX_SNAPSHOT_DISPATCH_MODE3_BUDGET_CAP 131072u
// Opt-in flag in WafexPersistentDispatchHooks::enable_direct_chaining (bit 2).
// When set alongside multiblock (bit 1), yields WafexSlice (KW_EV_BUDGET)
// once the current slice has made forward progress (run->retired > entry) and
// remaining budget < max_limit (or on a zero-progress multiblock prologue exit),
// eliminating un-cached budget-tail recompiles without breaking TF single-step
// (budget == 1 enters with zero progress in the slice and still retires 1).
#define WAFEX_PERSISTENT_CHAIN_YIELD_BUDGET_TAIL 4u

// Optional caller-owned, 64-byte-aligned in-Wasm WasmTailCache matching
// FEXCore::CPU::WasmTailCache wire layout verbatim (IRCompiler.cpp:3088-3233):
//   offset 0:  uint64_t local_epoch
//   offset 64: entries[65536] of { uint64_t guest_rip; uint32_t slot; uint32_t epoch; }
// Keeping this caller-owned keeps SnapshotDispatch .data=0 / .bss=0 and zero
// bloat in WafexSnapshotDispatchInstance.
#ifndef WAFEX_INLINE_WASM_TAIL_CACHE_SIZE
#define WAFEX_INLINE_WASM_TAIL_CACHE_SIZE 65536u
#endif
WAFEX_DISPATCH_ASSERT(WAFEX_INLINE_WASM_TAIL_CACHE_SIZE >= 65536u &&
                   (WAFEX_INLINE_WASM_TAIL_CACHE_SIZE &
                    (WAFEX_INLINE_WASM_TAIL_CACHE_SIZE - 1u)) == 0u,
               "WAFEX_INLINE_WASM_TAIL_CACHE_SIZE must be a power of two >= 65536");
#define WAFEX_INLINE_WASM_TAIL_CACHE_WAYS 2u
#define WAFEX_INLINE_WASM_TAIL_CACHE_SETS \
    (WAFEX_INLINE_WASM_TAIL_CACHE_SIZE / WAFEX_INLINE_WASM_TAIL_CACHE_WAYS)
#define WAFEX_INLINE_WASM_TAIL_CACHE_HASH_MUL 0x9E3779B97F4A7C15ULL
#define WAFEX_INLINE_WASM_TAIL_CACHE_FRAME_L2_OFFSET 3344u
#define WAFEX_INLINE_WASM_TAIL_CACHE_FRAME_EPOCH_OFFSET 1920u
struct WafexInlineWasmTailCacheEntry {
    uint64_t guest_rip;
    uint32_t slot;
    uint32_t epoch;
};
WAFEX_DISPATCH_ASSERT(sizeof(struct WafexInlineWasmTailCacheEntry) == 16u,
               "WafexInlineWasmTailCacheEntry must be 16 bytes");
WAFEX_DISPATCH_ASSERT(WAFEX_INLINE_WASM_TAIL_CACHE_SIZE == 65536u,
               "2-way inline WasmTailCache requires 65536 entries (32768x2, 1 MiB)");
struct WafexInlineWasmTailCache {
    WAFEX_DISPATCH_ALIGNAS(64) uint64_t local_epoch;
    uint64_t fast_hits;
    struct WafexInlineWasmTailCacheEntry last_entry0;
    struct WafexInlineWasmTailCacheEntry last_entry1;
    // Set byte mask ((sets - 1) << 5) in pre-existing alignas(64) padding (offset 48).
    uint64_t byte_mask;
    // 2-way set-associative layout: set s occupies entries[2*s] (MRU) and
    // entries[2*s + 1] (LRU) inside one 32-byte half cache line (total 1 MiB).
    WAFEX_DISPATCH_ALIGNAS(64) struct WafexInlineWasmTailCacheEntry
        entries[WAFEX_INLINE_WASM_TAIL_CACHE_SIZE];
};
WAFEX_DISPATCH_ASSERT(offsetof(struct WafexInlineWasmTailCache, byte_mask) == 48u,
               "WafexInlineWasmTailCache::byte_mask must sit at byte offset 48");
WAFEX_DISPATCH_ASSERT(offsetof(struct WafexInlineWasmTailCache, entries) == 64u,
               "WafexInlineWasmTailCache::entries must sit at byte offset 64");

struct WafexSnapshotDispatchHooks {
    uint32_t hooks_size;
    uint32_t reserved;
    WafexSnapshotLookupBlockWithSnapshotFn lookup_block_with_snapshot;
    // Optional caller-owned counter. It is incremented only when this
    // second-level lookup returns a validated persistent block.
    uint64_t *pfn_rebind_hits;
    // Optional caller-owned resolved tail cache for Mode 1/3 direct chaining.
    // Size-gated by WAFEX_SNAPSHOT_DISPATCH_TAIL_CACHE_SIZE.
    struct WafexResolvedTailCache *tail_cache;
    // Optional v4 inline epoch/flush word: (epoch << 1) | flush_pending.
    // When non-NULL and equal to (active_epoch << 1) with no pending IRQ,
    // WafexResolveExternalTailTarget skips synchronize() on steady-state hits.
    // Size-gated by WAFEX_SNAPSHOT_DISPATCH_INLINE_EPOCH_SIZE.
    const uint64_t *inline_epoch_flags;
    // Opt-in caller-owned in-Wasm WasmTailCache wired into frame L2Pointer (3344)
    // and MonoBackpatcherWrite (1920) so generated blocks hit return_call_indirect
    // directly with zero C helper call on RET/JMP/CALL/computed-goto transitions.
    // Size-gated by WAFEX_SNAPSHOT_DISPATCH_INLINE_WASM_TAIL_CACHE_SIZE.
    struct WafexInlineWasmTailCache *inline_wasm_tail_cache;
    // Optional direct unshifted atomic epoch word (uint64_t, low 32 bits read
    // by generated blocks). If NULL, falls back to inst->active_inline_tail_epoch.
    // Size-gated by WAFEX_SNAPSHOT_DISPATCH_INLINE_TAIL_EPOCH_SIZE.
    const uint64_t *inline_tail_epoch_ptr;
    // Optional caller-owned YMM[0..15][255:128] upper-lane buffer (256 B),
    // mapped to CoreState::avx_high (frame offset 192 / 0xC0).
    // Size-gated by WAFEX_SNAPSHOT_DISPATCH_AVX_HIGH_SIZE.
    uint64_t (*avx_high)[2];
    // Optional caller-owned XCR0 value pointer (defaults to 0x3 when NULL).
    // CPUID OSXSAVE/AVX/AVX2/FMA/F16C remain closed until guest extended-state
    // save/restore is verified end-to-end.
    // Size-gated by WAFEX_SNAPSHOT_DISPATCH_XCR0_SIZE.
    const uint64_t *xcr0_ptr;
    // Optional caller-owned 4-element tail-resolve miss reason histogram:
    //   [0] budget_zero_or_gate   (!active_tail_source_bound || !budget || *irq)
    //   [1] lookup_limit_exceeded (tail_cache hit rejected: hit->count > lookup_limit)
    //   [2] l2_conflict_fast_hit  (tail_cache hit; missed inline WasmTailCache)
    //   [3] slow_lookup           (fell through to resolve_external_tail_slow)
    // Mutually exclusive: sum(reasons[0..3]) == tail_resolve_calls in Mode 1/3.
    // Size-gated by WAFEX_SNAPSHOT_DISPATCH_TAIL_MISS_REASONS_SIZE.
    uint64_t *tail_miss_reasons;
#if defined(WAFEX_EXPERIMENTAL_CIR_SIDECAR) && WAFEX_EXPERIMENTAL_CIR_SIDECAR
    // Opt-in wafex-owned CIR3/JIT block-entry selection & promotion sidecar.
    // Size-gated by WAFEX_SNAPSHOT_DISPATCH_CIR_SIDECAR_SIZE.
    struct WafexCirSidecar *cir_sidecar;
#endif
};

#define WAFEX_SNAPSHOT_DISPATCH_LOOKUP_HOOKS_SIZE \
    (offsetof(struct WafexSnapshotDispatchHooks, lookup_block_with_snapshot) + \
     sizeof(WafexSnapshotLookupBlockWithSnapshotFn))
#define WAFEX_SNAPSHOT_DISPATCH_REBIND_COUNTER_SIZE \
    (offsetof(struct WafexSnapshotDispatchHooks, pfn_rebind_hits) + \
     sizeof(uint64_t *))
#define WAFEX_SNAPSHOT_DISPATCH_TAIL_CACHE_SIZE \
    (offsetof(struct WafexSnapshotDispatchHooks, tail_cache) + \
     sizeof(struct WafexResolvedTailCache *))
#define WAFEX_SNAPSHOT_DISPATCH_INLINE_EPOCH_SIZE \
    (offsetof(struct WafexSnapshotDispatchHooks, inline_epoch_flags) + \
     sizeof(const uint64_t *))
#define WAFEX_SNAPSHOT_DISPATCH_INLINE_WASM_TAIL_CACHE_SIZE \
    (offsetof(struct WafexSnapshotDispatchHooks, inline_wasm_tail_cache) + \
     sizeof(struct WafexInlineWasmTailCache *))
#define WAFEX_SNAPSHOT_DISPATCH_INLINE_TAIL_EPOCH_SIZE \
    (offsetof(struct WafexSnapshotDispatchHooks, inline_tail_epoch_ptr) + \
     sizeof(const uint64_t *))
#define WAFEX_SNAPSHOT_DISPATCH_AVX_HIGH_SIZE \
    (offsetof(struct WafexSnapshotDispatchHooks, avx_high) + \
     sizeof(uint64_t (*)[2]))
#define WAFEX_SNAPSHOT_DISPATCH_XCR0_SIZE \
    (offsetof(struct WafexSnapshotDispatchHooks, xcr0_ptr) + \
     sizeof(const uint64_t *))
#define WAFEX_SNAPSHOT_DISPATCH_TAIL_MISS_REASONS_SIZE \
    (offsetof(struct WafexSnapshotDispatchHooks, tail_miss_reasons) + \
     sizeof(uint64_t *))
#if defined(WAFEX_EXPERIMENTAL_CIR_SIDECAR) && WAFEX_EXPERIMENTAL_CIR_SIDECAR
#define WAFEX_SNAPSHOT_DISPATCH_CIR_SIDECAR_SIZE \
    (offsetof(struct WafexSnapshotDispatchHooks, cir_sidecar) + \
     sizeof(struct WafexCirSidecar *))
#endif
enum WafexTailMissReason {
    WafexTailMissBudgetZeroOrGate = 0u,
    WafexTailMissLookupLimitExceeded = 1u,
    WafexTailMissL2ConflictFastHit = 2u,
    WafexTailMissSlowLookup = 3u,
    WafexTailMissReasonCount = 4u,
};

// Experimental CIR telemetry. Failure buckets are mutually exclusive per
// resolver miss; history buckets are observations, not additional misses.
// Follow buckets describe the first subsequent dispatch at the same RIP.
enum WafexTailPathIndex {
    WafexTailPathModeDisabled = 0,
    WafexTailPathSourceUnbound,
    WafexTailPathBudgetZero,
    WafexTailPathIRQ,
    WafexTailPathSyncFailed,
    WafexTailPathFlush,
    WafexTailPathPrepareFailed,
    WafexTailPathLookupMiss,
    WafexTailPathLookupError,
    WafexTailPathInvalidBlock,
    WafexTailPathLimitMismatch,
    WafexTailPathCountMode,
    WafexTailPathWritable,
    WafexTailPathInvalidSlot,
    WafexTailPathEpochChanged,
    WafexTailPathBindFailed,
    WafexTailPathPostBindSyncFailed,
    WafexTailPathPostBindFlush,
    WafexTailPathPostBindEpochChanged,
    WafexTailPathPostBindIRQ,
    WafexTailPathHistoryMiss,
    WafexTailPathHistoryEpoch,
    WafexTailPathHistoryLimit,
    WafexTailPathHistorySlow,
    WafexTailPathHistoryAbsent,
    WafexTailPathFollowPrimary,
    WafexTailPathFollowSnapshot,
    WafexTailPathFollowCIREarly,
    WafexTailPathFollowCIRLate,
    WafexTailPathFollowCIRNoProgress,
    WafexTailPathFollowCompile,
    WafexTailPathFollowBypass,
    WafexTailPathFollowPCChanged,
    WafexTailPathFollowAbandoned,
    WafexTailPathCount
};

struct WafexPersistentDispatchHooks;
struct WafexSnapshotDispatchInstance {
    // MUST remain at offset 0 so WafexResolveExternalTailTarget(frame_address)
    // recovers the per-vCPU instance in one cast with zero TLS and zero Wasm
    // block ABI changes.
    WAFEX_DISPATCH_ALIGNAS(64) unsigned char state[WAFEX_SNAPSHOT_DISPATCH_EXTENDED_SIZE];
    WAFEX_DISPATCH_ALIGNAS(16) unsigned char snapshot[WAFEX_SNAPSHOT_DISPATCH_MAX_GUEST_BYTES + 15u];
    WAFEX_DISPATCH_ALIGNAS(16) unsigned char previous[WAFEX_SNAPSHOT_DISPATCH_MAX_GUEST_BYTES + 15u];
    unsigned char compiled_wasm[WAFEX_SNAPSHOT_DISPATCH_WASM_BUFFER_SIZE];
    const struct WafexPersistentDispatchHooks *active_hooks;
    struct WafexRun *active_run;
    uint64_t active_epoch;
    struct WafexResolvedTailCache *active_tail_cache;
    const uint64_t *active_inline_epoch_flags;
    // W34: preserve warm epoch-keyed tail_cache across benign syscalls/slices.
    struct WafexResolvedTailCache *last_tail_cache_ptr;
    const void *last_tail_cache_opaque;
    uint64_t last_tail_cache_epoch;
    // W37b: opt-in in-Wasm WasmTailCache (L2Pointer=3344, Epoch=1920).
    struct WafexInlineWasmTailCache *active_inline_wasm_tail_cache;
    const uint64_t *active_inline_tail_epoch_ptr;
    struct WafexInlineWasmTailCache *last_inline_wasm_tail_cache_ptr;
    const void *last_inline_wasm_tail_cache_opaque;
    uint64_t active_inline_tail_epoch;
    uint32_t active_tail_transitions;
    uint8_t active_force_bypass;
    uint8_t active_tail_source_bound;
    uint8_t active_tail_fast_mode;
    uint8_t active_target_limit;
    void *active_tail_stats;
    const volatile uint32_t *active_irq;
    void *active_opaque;
    void *active_bind_tail_fn;
    uint64_t *active_tail_miss_reasons;
#if defined(WAFEX_EXPERIMENTAL_CIR_SIDECAR) && WAFEX_EXPERIMENTAL_CIR_SIDECAR
    struct WafexCirSidecar *active_tail_sidecar;
    uint64_t tail_path_pc;
    uint8_t tail_path_pending;
#endif
};

#ifdef __cplusplus
extern "C" {
#endif
void WafexBindExternalMemory(struct WafexRun *, void *frame);
#if defined(WAFEX_EXT_CACHE_BATCH_GROUPS) && WAFEX_EXT_CACHE_BATCH_GROUPS
int WafexPersistentDispatchHasBatchHooks(
    const struct WafexPersistentDispatchHooks *hooks);
#endif
enum WafexStop WafexDispatchPersistentInstance(
    struct WafexSnapshotDispatchInstance *instance,
    struct WafexRun *run,
    const struct WafexPersistentDispatchHooks *hooks,
    const struct WafexSnapshotDispatchHooks *snapshot_hooks);
#ifndef WAFEX_DISPATCH_NO_LEGACY_GLOBAL
enum WafexStop WafexDispatchSnapshots(struct WafexRun *run);
// Additive entry point for callers that can provide the optional
// snapshot-aware lookup. A null/short sidecar follows the existing
// lookup/compile path without calling an extension hook.
enum WafexStop WafexDispatchPersistentWithSnapshotHooks(
    struct WafexRun *run,
    const struct WafexPersistentDispatchHooks *hooks,
    const struct WafexSnapshotDispatchHooks *snapshot_hooks);
#endif
#ifdef __cplusplus
}
#endif

#undef WAFEX_SNAPSHOT_DISPATCH_NOEXCEPT

#undef WAFEX_DISPATCH_ASSERT
#undef WAFEX_DISPATCH_ALIGNAS
