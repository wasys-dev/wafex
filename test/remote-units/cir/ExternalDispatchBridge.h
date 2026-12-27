// SPDX-License-Identifier: MIT
#pragma once

#include "SnapshotDispatch.h"

#include <stddef.h>

#ifndef WAFEX_EXT_CACHE_BATCH_GROUPS
#define WAFEX_EXT_CACHE_BATCH_GROUPS 0u
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define WAFEX_PERSISTENT_DISPATCH_HOOKS_VERSION 3u
#define WAFEX_EXTERNAL_DIRECT_CHAIN_QUANTUM 32u
#define WAFEX_PERSISTENT_MAX_PAGES 2u
#define WAFEX_PERSISTENT_MAX_GUEST_BYTES (15u * 64u)
#define WAFEX_PERSISTENT_WASM_BUFFER_SIZE 65536u
#define WAFEX_PERSISTENT_ZERO_PROGRESS_RETRY_LIMIT 8u
#define WAFEX_PERSISTENT_DIRECT_CHAIN_EXIT_SLOT 0u

#ifdef __cplusplus
#define WAFEX_DISPATCH_NOEXCEPT noexcept
#else
#define WAFEX_DISPATCH_NOEXCEPT
#endif

enum WafexPersistentBlockResult {
  WafexPersistentBlockError = -1,
  WafexPersistentBlockMiss = 0,
  WafexPersistentBlockReady = 1,
  WafexPersistentBlockNeedPage = 2,
};

enum WafexPersistentSyncFlags {
  WafexPersistentNeedDataCacheFlush = 1u << 0,
};

enum WafexSnapshotCompileResult {
  WafexSnapshotCompileError = 0,
  WafexSnapshotCompileNeedPage = -1,
  WafexSnapshotCompileBufferTooSmall = -2,
  // Additive v1.9.38 status: direct branch targets a 2nd non-contiguous page.
  // Leaves NeedPage (-1) untouched and never collides with Wasm modules (>=8 B).
  WafexSnapshotCompileNeedBranchPage = 5,
#if defined(WAFEX_EXPERIMENTAL_CIR_SIDECAR) && WAFEX_EXPERIMENTAL_CIR_SIDECAR
  // Additive H3 W351 status: distinct out-of-band CIR3 draft sentinel (NOT a Wasm
  // module, NEVER 0, NEVER guestLen in out_decoded). Consumed strictly AFTER
  // compile_window_close + flush_all check + live ASID/leaf_pte/full-byte recheck.
  WafexSnapshotCompileCirDraft = -5,
#endif
};

// source_length == 1 prepares the PC's current page before lookup. After a
// compile miss, the dispatcher calls this again with the fetched source span
// and the compiler's decoded count; the adapter resolves exact page metadata
// and invokes H1/C1 PrepareBlock for the current (as_id, mode, code_gen).
typedef int (*WafexPersistentPrepareBlockFn)(
    void *opaque, uint64_t guest_pc, unsigned source_length,
    uint32_t decoded_count, uint32_t writable_hint) WAFEX_DISPATCH_NOEXCEPT;

// Converts raw x86 guest bytes into a complete Wasm module before any slot is
// published. Positive return is the Wasm byte length, -1 is NeedPage (which
// must publish nothing), -2 is BufferTooSmall (triggers limit-halving retry),
// and zero/other negative values are compile failures (also retried by halving
// while limit > 1 for backward compatibility with older host wrappers).
// This signature matches C1's compiler callback so its adapter can expose a
// thin opaque trampoline without copying the compiler implementation.
typedef int (*WafexPersistentCompileSnapshotFn)(
    void *opaque, uint64_t guest_pc, const unsigned char *guest_bytes,
    unsigned guest_length, unsigned *out_decoded_count,
    unsigned char *wasm_bytes, unsigned wasm_capacity, unsigned limit);

typedef int (*WafexPersistentLookupBlockFn)(
    void *opaque, uint64_t guest_pc, unsigned limit, uint64_t *out_handle,
    uint64_t *out_table_slot, WafexSnapshotBlock *out_fn,
    unsigned *out_count, unsigned *out_writable) WAFEX_DISPATCH_NOEXCEPT;

// This callback receives compiled Wasm module bytes only. It is intentionally
// signature-identical to H1's WafexExtCacheInstallBlock and C1's
// WafexExternalCodeCacheAdapterInstallBlock callbacks.
typedef int (*WafexPersistentInstallBlockFn)(
    void *opaque, uint64_t guest_pc, const unsigned char *bytes, unsigned len,
    unsigned limit, unsigned writable, uint64_t *out_handle,
    uint64_t *out_table_slot, WafexSnapshotBlock *out_fn,
    unsigned *out_count, unsigned *out_persistent) WAFEX_DISPATCH_NOEXCEPT;

typedef void (*WafexPersistentReleaseBlockFn)(
    void *opaque, uint64_t handle, uint64_t table_slot) WAFEX_DISPATCH_NOEXCEPT;
typedef int (*WafexPersistentReleaseAllFn)(void *opaque) WAFEX_DISPATCH_NOEXCEPT;
typedef int (*WafexPersistentSyncInvalidationFn)(
    void *opaque, uint64_t *out_epoch, uint32_t *out_flags) WAFEX_DISPATCH_NOEXCEPT;
typedef void (*WafexPersistentDataCacheFlushFn)(void *opaque) WAFEX_DISPATCH_NOEXCEPT;
typedef uint64_t (*WafexPersistentTakeEvictionsFn)(void *opaque)
    WAFEX_DISPATCH_NOEXCEPT;
typedef int (*WafexPersistentBindDirectChainingFn)(
    void *opaque, void *frame, uint64_t epoch) WAFEX_DISPATCH_NOEXCEPT;
typedef void (*WafexPersistentCacheDirectTargetFn)(
    void *opaque, uint64_t guest_pc, uint64_t handle, uint64_t table_slot,
    uint64_t epoch_before, uint64_t epoch_after) WAFEX_DISPATCH_NOEXCEPT;
typedef int (*WafexPersistentBindTailSourceFn)(
    void *opaque, uint64_t handle, uint64_t table_slot, uint32_t exit_slot)
    WAFEX_DISPATCH_NOEXCEPT;
typedef void (*WafexPersistentClearTailSourceFn)(void *opaque)
    WAFEX_DISPATCH_NOEXCEPT;
// Optional: returns the exact proven consumed x86 byte span [1, guest_length]
// for the most recent successful compile_snapshot() call, or 0 if unknown
// (fail closed to full snapshot_length).
typedef uint32_t (*WafexPersistentTakeConsumedBytesFn)(void *opaque)
    WAFEX_DISPATCH_NOEXCEPT;
// Optional: records the proven consumed x86 byte span [0, consumed_bytes)
// (0 or > guest_length fails closed to full guest_length) immediately after
// prepare_block() and before install_block(), matching
// WafexExternalCodeCacheAdapterRecordConsumedSource() when paired with
// WafexExternalCodeCacheAdapterSetDeferCompileSourceHash(adapter, 1u).
typedef int (*WafexPersistentRecordConsumedSourceFn)(
    void *opaque, uint64_t guest_pc, const unsigned char *guest_bytes,
    unsigned guest_length, unsigned consumed_bytes) WAFEX_DISPATCH_NOEXCEPT;
// Optional size-gated v1.9.38 non-contiguous 2-page branch-trace callbacks.
// Queried only when compile_snapshot() returns WafexSnapshotCompileNeedBranchPage (5).
typedef uint64_t (*WafexPersistentGetRequestedBranchPageFn)(void *opaque)
    WAFEX_DISPATCH_NOEXCEPT;
typedef int (*WafexPersistentCompileSnapshot2PageFn)(
    void *opaque, uint64_t guest_pc,
    const unsigned char *page1_bytes, unsigned page1_length,
    uint64_t page2_base, const unsigned char *page2_bytes,
    unsigned page2_length, unsigned *out_decoded_count,
    unsigned char *wasm_bytes, unsigned wasm_capacity,
    unsigned limit, uint32_t flags) WAFEX_DISPATCH_NOEXCEPT;
typedef int (*WafexPersistentPrepareBlock2PageFn)(
    void *opaque, uint64_t guest_pc, unsigned source_length,
    uint64_t page2_base, uint32_t decoded_count, uint32_t writable_hint)
    WAFEX_DISPATCH_NOEXCEPT;
// Optional size-gated C2 W126 paired 2-page SipHash-2-4-128 source recorder.
// Hashes BOTH page 0 [0, consumed_or_len) and full page 1 [0, page2_length)
// so 2-page RO entries can safely survive unbind_all / switch_address_space().
typedef int (*WafexPersistentRecordConsumedSource2PageFn)(
    void *opaque, uint64_t guest_pc,
    const unsigned char *page1_bytes, unsigned page1_length,
    unsigned consumed_bytes,
    const unsigned char *page2_bytes, unsigned page2_length)
    WAFEX_DISPATCH_NOEXCEPT;

#if WAFEX_EXT_CACHE_BATCH_GROUPS
// Opt-in batch-group callbacks matching WafexCompileRegionBatch (H1-w254/w255)
// and WafexExternalCodeCacheAdapterInstallBatchGroup (C1-w68/w70).
// Exact 0 B struct delta when WAFEX_EXT_CACHE_BATCH_GROUPS == 0u.
typedef int (*WafexPersistentCompileBatchFn)(
    void *opaque, uint64_t page_pc, const unsigned char *page_bytes,
    unsigned page_len, const uint64_t *entry_pcs, uint32_t entry_count,
    unsigned char *wasm_bytes, unsigned wasm_capacity,
    uint32_t *out_decoded_counts, uint32_t *out_region_count)
    WAFEX_DISPATCH_NOEXCEPT;
// `members` points to an array of `count` struct WafexExtCacheBatchMember.
// Kept void* here so ExternalDispatchBridge.h stays decoupled from Runtime headers.
typedef int (*WafexPersistentInstallBatchFn)(
    void *opaque, uint64_t as_id, uint64_t mode, uint64_t code_gen,
    uint64_t handle, const void *members, uint32_t count,
    uint32_t *out_entry_indices) WAFEX_DISPATCH_NOEXCEPT;
#endif

struct WafexPersistentDispatchStats {
  // Count successful and missed persistent lookup callback results.
  uint64_t cache_hits;
  uint64_t cache_misses;
  uint64_t compiles;
  uint64_t need_pages;
  uint64_t compile_failures;
  // Count non-persistent installs that enter the JIT.
  uint64_t transient_steps;
  // Count sync_invalidation callback invocations and completed Order-B flushes.
  uint64_t invalidation_drains;
  uint64_t order_b_flushes;
  uint64_t evictions;
  uint64_t retired_instructions;
  // Appended v3 telemetry. These are written only when stats_size advertises
  // this extension. dispatcher_entries counts outer calls into a Wasm block;
  // tail_resolve_* count resolver calls/returns. direct_tail_hits counts
  // validated table slots returned by the resolver. In-Wasm TailCache hits
  // bypass this callback and are evidenced by fewer dispatcher_entries.
  uint64_t dispatcher_entries;
  uint64_t tail_resolve_calls;
  uint64_t tail_resolve_hits;
  uint64_t tail_resolve_misses;
  uint64_t direct_tail_hits;
};

struct WafexPersistentDispatchHooks {
  uint32_t version;
  uint32_t struct_size;
  void *opaque;

  // Mode 0 production pipeline: prepare metadata, lookup, then on a miss
  // compile guest bytes to Wasm and install only that compiled module.
  WafexPersistentPrepareBlockFn prepare_block;
  WafexPersistentCompileSnapshotFn compile_snapshot;

  // The adapter owns address-space/mode identity and code-page dependencies.
  // It keys C1 by (as_id, mode, guest_pc, code_gen) and validates H3/Z1 state.
  // A lookup hit must return a currently live function and callable table slot
  // in [1, UINT32_MAX], matching WasmTailCacheEntry::Slot and table32 calls.
  // A ready result with count > limit is treated as a miss; writable results
  // are bypassed and compiled one instruction at a time.
  WafexPersistentLookupBlockFn lookup_block;
  WafexPersistentInstallBlockFn install_block;
  // Releases only non-persistent installs (writable/Order-B single-step).
  WafexPersistentReleaseBlockFn release_block;
  // Shutdown and fatal reset must release all C1-owned and Z1-adopted slots.
  WafexPersistentReleaseAllFn release_all;

  // Drain H3 events, invalidate C1 entries, and report the current global
  // Wafex tail-cache epoch. Bump the epoch on (as_id, mode) changes and any
  // code_gen change, before releasing or reusing a Z1 table slot. The callback
  // must preserve (as_id, code_gen) scoping; any Order-B flush request is
  // returned in flags.
  WafexPersistentSyncInvalidationFn sync_invalidation;
  WafexPersistentDataCacheFlushFn on_data_cache_flush;
  // Optional adapter counter sampler. It returns the eviction delta since the
  // previous sample; the dispatcher adds it without owning cache policy.
  WafexPersistentTakeEvictionsFn take_evictions;

  // Mode 1 hooks. bind_direct_chaining installs the existing WasmTailCache
  // and global epoch pointers in the materialized FEX frame. cache_target
  // must use WasmTailCache::Insert(epoch_before, epoch_after); C1 must bump
  // the global epoch before releasing/evicting any adopted slot.
  WafexPersistentBindDirectChainingFn bind_direct_chaining;
  WafexPersistentCacheDirectTargetFn cache_direct_target;

  // Bit 0 enables direct chaining; bit 1 permits multiblock compilation.
  // Modes 0/1/2/3 are respectively off, single-insn direct, multiblock only,
  // and multiblock direct. Only modes with bit 0 require direct callbacks.
  uint32_t enable_direct_chaining;
  uint32_t reserved;
  // Caller-owned cumulative counters. Null disables stats collection.
  struct WafexPersistentDispatchStats *stats;

  // Optional extension to the v3 prefix. These callbacks bind the persistent
  // source block before JIT entry and clear it immediately after the complete
  // tail-call chain returns. Snapshot blocks expose one dispatcher-managed
  // source exit, currently numbered zero. Transient blocks never bind.
  WafexPersistentBindTailSourceFn bind_tail_source;
  WafexPersistentClearTailSourceFn clear_tail_source;
  // Size of the caller-owned stats object. Zero/absent preserves the original
  // stats prefix without writing any appended telemetry fields.
  uint32_t stats_size;
  uint32_t stats_reserved;
#if WAFEX_EXT_CACHE_BATCH_GROUPS
  // Optional size-gated batch-group extension (absent when BATCH_GROUPS=0).
  // Read ONLY when hooks->struct_size >= WAFEX_PERSISTENT_DISPATCH_HOOKS_BATCH_SIZE.
  WafexPersistentCompileBatchFn compile_batch;
  WafexPersistentInstallBatchFn install_batch;
#endif
  // Optional size-gated getter returning the exact proven consumed x86 byte
  // span [1, guest_length] for the most recent successful compile_snapshot()
  // call, or 0u to fail closed to full snapshot_length. Read ONLY when
  // hooks->struct_size >= WAFEX_PERSISTENT_DISPATCH_HOOKS_CONSUMED_BYTES_SIZE.
  WafexPersistentTakeConsumedBytesFn take_consumed_bytes;
  // Optional size-gated post-compile source-hash recorder (v1.9.31). When
  // paired with WafexExternalCodeCacheAdapterSetDeferCompileSourceHash(ad, 1u),
  // hashes [0, consumed_bytes) exactly once (0 fails closed to full length).
  // Read ONLY when
  // hooks->struct_size >= WAFEX_PERSISTENT_DISPATCH_HOOKS_RECORD_CONSUMED_SIZE.
  WafexPersistentRecordConsumedSourceFn record_consumed_source;
  // Optional size-gated v1.9.38 2-page branch-trace extension.
  // Read ONLY when hooks->struct_size >= WAFEX_PERSISTENT_DISPATCH_HOOKS_BRANCH_PAGE_SIZE.
  WafexPersistentGetRequestedBranchPageFn get_requested_branch_page;
  WafexPersistentCompileSnapshot2PageFn compile_snapshot_2page;
  WafexPersistentPrepareBlock2PageFn prepare_block_2page;
  // Optional size-gated C2 W126 2-page source-hash recorder.
  // Read ONLY when hooks->struct_size >= WAFEX_PERSISTENT_DISPATCH_HOOKS_RECORD_2PAGE_SIZE.
  WafexPersistentRecordConsumedSource2PageFn record_consumed_source_2page;
};

// Keep accepting callers compiled against the original v3 struct. The tail
// callbacks are read only when struct_size covers both appended fields.
#define WAFEX_PERSISTENT_DISPATCH_HOOKS_V3_BASE_SIZE \
  offsetof(struct WafexPersistentDispatchHooks, bind_tail_source)
#define WAFEX_PERSISTENT_DISPATCH_HOOKS_TAIL_SOURCE_SIZE \
  (offsetof(struct WafexPersistentDispatchHooks, clear_tail_source) + \
   sizeof(WafexPersistentClearTailSourceFn))
#define WAFEX_PERSISTENT_DISPATCH_HOOKS_STATS_SIZE \
  (offsetof(struct WafexPersistentDispatchHooks, stats_reserved) + \
   sizeof(uint32_t))
#if WAFEX_EXT_CACHE_BATCH_GROUPS
#define WAFEX_PERSISTENT_DISPATCH_HOOKS_BATCH_SIZE \
  (offsetof(struct WafexPersistentDispatchHooks, install_batch) + \
   sizeof(WafexPersistentInstallBatchFn))
#endif
#define WAFEX_PERSISTENT_DISPATCH_HOOKS_CONSUMED_BYTES_SIZE \
  (offsetof(struct WafexPersistentDispatchHooks, take_consumed_bytes) + \
   sizeof(WafexPersistentTakeConsumedBytesFn))
#define WAFEX_PERSISTENT_DISPATCH_HOOKS_RECORD_CONSUMED_SIZE \
  (offsetof(struct WafexPersistentDispatchHooks, record_consumed_source) + \
   sizeof(WafexPersistentRecordConsumedSourceFn))
#define WAFEX_PERSISTENT_DISPATCH_HOOKS_BRANCH_PAGE_SIZE \
  (offsetof(struct WafexPersistentDispatchHooks, prepare_block_2page) + \
   sizeof(WafexPersistentPrepareBlock2PageFn))
#define WAFEX_PERSISTENT_DISPATCH_HOOKS_RECORD_2PAGE_SIZE \
  (offsetof(struct WafexPersistentDispatchHooks, record_consumed_source_2page) + \
   sizeof(WafexPersistentRecordConsumedSource2PageFn))
#define WAFEX_PERSISTENT_DISPATCH_STATS_MODE3_SIZE \
  (offsetof(struct WafexPersistentDispatchStats, direct_tail_hits) + \
   sizeof(uint64_t))

// Use this initializer when constructing hooks in C. Direct chaining remains
// zero-initialized; callers must set it explicitly with complete callbacks.
#define WAFEX_PERSISTENT_DISPATCH_HOOKS_INIT \
  { WAFEX_PERSISTENT_DISPATCH_HOOKS_VERSION, \
    sizeof(struct WafexPersistentDispatchHooks), 0 }

// When no cache hooks are provided, this preserves the legacy snapshot path.
enum WafexStop WafexDispatchPersistent(
    struct WafexRun *run,
    const struct WafexPersistentDispatchHooks *hooks);

// Explicit teardown for process/CPU shutdown. Fatal WafexUnsupported dispatch
// exits invoke the same callback automatically. Returns nonzero only when C1
// and Z1 confirm release completion.
int WafexPersistentDispatchReleaseAll(
    const struct WafexPersistentDispatchHooks *hooks);

// Imported by generated blocks when the existing JIT TailCache misses.
// A zero result returns to the outer dispatcher for IRQ/budget handling.
#if defined(__wasm__)
__attribute__((export_name("WafexResolveExternalTailTarget")))
#endif
uint64_t WafexResolveExternalTailTarget(uint64_t frame_address);

#ifdef __cplusplus
}
#endif

#undef WAFEX_DISPATCH_NOEXCEPT
