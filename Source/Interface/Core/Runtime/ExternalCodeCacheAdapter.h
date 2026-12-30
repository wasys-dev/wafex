// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Core/Runtime/ExternalCodeCacheFreestanding.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#define WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT noexcept
#else
#define WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT
#endif

#define WAFEX_EXT_CACHE_ADAPTER_TRANSIENT_CAP 64u
#define WAFEX_EXT_CACHE_ADAPTER_Z1_SLOT_OK 0
#define WAFEX_EXT_CACHE_ADAPTER_Z1_SLOT_FULL 1
#define WAFEX_EXT_CACHE_ADAPTER_COMPILE_ERROR 0
#define WAFEX_EXT_CACHE_ADAPTER_COMPILE_NEED_PAGE (-1)

// Metadata must describe every granted executable page covering the source
// snapshot. For a block crossing a 4 KiB boundary, page_count must be two.
struct WafexExternalCodeCacheBlockMetadata {
  uint64_t as_id;
  uint64_t mode;
  uint64_t global_code_gen;
  struct WafexExtCachePage pages[WAFEX_EXT_CACHE_MAX_PAGES];
  uint32_t page_count;
  uint32_t effective_writable;
  uint32_t need_data_cache_flush;
  uint32_t reserved;
};

// Return -1 for NeedPage, a positive Wasm byte length on success, and zero or
// another negative value on compile failure. The output instruction count is
// the compiler's decoded count, never an adapter default.
typedef int (*WafexExternalCodeCacheCompileSnapshotFn)(
    void *user_data, uint64_t guest_pc, const unsigned char *x86_bytes,
    unsigned x86_length, unsigned *out_decoded, unsigned char *wasm_bytes,
    unsigned wasm_capacity, unsigned instruction_limit);

// Return nonzero only when current address-space identity, grant metadata,
// permissions, PFNs and code generation have all been obtained successfully.
typedef int (*WafexExternalCodeCacheDescribeBlockFn)(
    void *user_data, uint64_t guest_pc, unsigned source_length,
    struct WafexExternalCodeCacheBlockMetadata *out_metadata);

/* Versioned descriptor callback. Unlike the legacy callback, this output is
 * size/version tagged and carries both non-wrapping generations per page. */
typedef int (*WafexExternalCodeCacheDescribeBlockV1Fn)(
    void *user_data, uint64_t guest_pc, unsigned source_length,
    WafexExternalMMBlockMetadataV1 *out_metadata);
typedef WafexExternalMMBlockMetadataV1
    WafexExternalCodeCacheBlockMetadataV1;
typedef int (*WafexExternalCodeCacheMarkCodePagesAndCheckGenV1Fn)(
    void *user_data, uint64_t asid,
    const WafexExternalMMPageDescV1 *pages, uint32_t page_count);

// These callback signatures are the C1 side of the thin Z1 adapter. Z1's
// enum status is preserved as an int: SLOT_OK is exactly zero, SLOT_FULL is
// one, and every other value is failure. The small kwfex-side wrapper copies
// its event records field by field; no function or struct pointer casts are
// part of this contract.
typedef int (*WafexExternalCodeCacheZ1PollFn)(
    void *user_data, struct WafexExtCacheInvEvent *out_events,
    uint32_t max_events, uint32_t *out_count, int *out_overflowed,
    uint64_t *out_as_id, uint64_t *out_global_code_gen,
    uint32_t *out_need_data_cache_flush);
typedef int (*WafexExternalCodeCacheZ1InstallFn)(
    void *user_data, const void *wasm_bytes, uint64_t wasm_length,
    uint64_t *out_handle, WafexSnapshotBlock *out_function,
    uint64_t *out_table_slot);
typedef int (*WafexExternalCodeCacheZ1ResolveFn)(
    void *user_data, uint64_t handle, WafexSnapshotBlock *out_function);
typedef int (*WafexExternalCodeCacheZ1ReleaseBatchFn)(
    void *user_data, const uint64_t *handles, uint32_t count,
    uint32_t *out_released);
typedef int (*WafexExternalCodeCacheZ1ReleaseAllFn)(void *user_data);
typedef void (*WafexExternalCodeCacheVoidFn)(void *user_data);

struct WafexExternalCodeCacheZ1Bindings {
  void *user_data;
  WafexExternalCodeCacheZ1PollFn poll_invalidation;
  WafexExternalCodeCacheZ1InstallFn install_module;
  WafexExternalCodeCacheZ1ResolveFn resolve_handle;
  WafexExternalCodeCacheZ1ReleaseBatchFn release_batch;
  WafexExternalCodeCacheZ1ReleaseAllFn release_all;
  WafexExternalCodeCacheVoidFn flush_data_cache;
  WafexExternalCodeCacheVoidFn bump_tail_cache_epoch;
  void *poll_user_data;
};

struct WafexExternalCodeCacheTransient {
  uint64_t handle;
  uint64_t table_slot;
  uint32_t valid;
  uint32_t reserved;
};

struct WafexExternalCodeCacheAdapter {
  struct WafexExtCache *cache;
  WafexExternalCodeCacheCompileSnapshotFn compile_snapshot;
  void *compile_user_data;
  WafexExternalCodeCacheDescribeBlockFn describe_block;
  void *describe_user_data;
  struct WafexExternalCodeCacheZ1Bindings z1;
  uint32_t persistent_reuse_enabled;
  // Boolean cache-registry gate (0/1), separate from the dispatch hook's
  // bitmask: 0=single-block, 2=multiblock, 3=multiblock plus direct chaining.
  // PopulateHooks leaves hooks.enable_direct_chaining at zero; the dispatcher
  // owner sets its bitmask explicitly after population.
  uint32_t enable_direct_chaining;
  void *bound_dispatch_frame;
  uint64_t bound_dispatch_epoch;
  uint32_t lookup_prepared;
  uint32_t force_transient_once;
  uint32_t active_transient;
  uint32_t last_release_batch_succeeded;
  uint64_t compile_calls;
  uint64_t compile_failures;
  uint64_t need_page_returns;
  uint64_t metadata_failures;
  uint64_t z1_full_retries;
  uint64_t transient_releases;
  // Optional v4 inline_epoch_flags atomic word encoding
  // (cache->epoch << 1) | flush_pending. Maintained on every AsSwitch,
  // invalidation, eviction, and Order-B flush flag transition.
  // Zero change to the v3 WafexPersistentDispatchHooks ABI.
  uint64_t *inline_epoch_flags;
  struct WafexExternalCodeCacheTransient
      transient[WAFEX_EXT_CACHE_ADAPTER_TRANSIENT_CAP];
  // Optional v1.9.31 opt-in: when nonzero, CompileSnapshot skips hashing the
  // full x86_length buffer so callers pairing it with RecordConsumedSource do
  // not double-hash. Defaults to 0 (legacy full-window fallback in
  // CompileSnapshot).
  uint32_t defer_compile_source_hash;
  // ExternalMM MTrack v1 is opt-in. Stage 2 must be enabled independently in
  // the adapter, dispatcher hook bitmask, and snapshot compiler mode. The
  // legacy callbacks remain the default/off fallback.
  uint32_t mtrack_enabled;
  // Separate Stage 2 opt-in; Stage 1 remains one instruction and unlinked.
  uint32_t mtrack_stage2_enabled;
  uint32_t mtrack_prefetch_valid;
  uint32_t mtrack_prefetch_guarded;
  uint32_t mtrack_stale;
  uint64_t mtrack_prefetch_pc;
  uint32_t mtrack_prefetch_len;
  uint32_t mtrack_prefetch_page_count;
  WafexExternalMMPageDescV1
      mtrack_prefetch_pages[WAFEX_MTRACK_MAX_PAGES];
  uint64_t mtrack_prefetch_asid;
  uint64_t mtrack_prefetch_mode;
  uint64_t mtrack_prefetch_global_code_gen;
  WafexExternalMMBlockMetadataV1 mtrack_prefetch_metadata;
  WafexExternalCodeCacheDescribeBlockV1Fn describe_block_v1;
  void *describe_block_v1_user_data;
  WafexExternalCodeCacheMarkCodePagesAndCheckGenV1Fn
      mark_code_pages_and_check_gen_v1;
  void *mark_code_pages_user_data;
};

int WafexExternalCodeCacheAdapterInit(
    struct WafexExternalCodeCacheAdapter *adapter,
    struct WafexExtCache *cache,
    WafexExternalCodeCacheCompileSnapshotFn compile_snapshot,
    void *compile_user_data,
    WafexExternalCodeCacheDescribeBlockFn describe_block,
    void *describe_user_data,
    const struct WafexExternalCodeCacheZ1Bindings *z1)
    WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;

int WafexExternalCodeCacheAdapterSetPersistentReuse(
    struct WafexExternalCodeCacheAdapter *adapter, uint32_t enabled)
    WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
int WafexExternalCodeCacheAdapterSetDeferCompileSourceHash(
    struct WafexExternalCodeCacheAdapter *adapter, uint32_t enabled)
    WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
int WafexExternalCodeCacheAdapterSetMTrackV1(
    struct WafexExternalCodeCacheAdapter *adapter, uint32_t enabled,
    WafexExternalCodeCacheDescribeBlockV1Fn describe_block,
    void *describe_user_data,
    WafexExternalCodeCacheMarkCodePagesAndCheckGenV1Fn mark_code_pages,
    void *mark_code_pages_user_data) WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
int WafexExternalCodeCacheAdapterSetMTrackStage2(
    struct WafexExternalCodeCacheAdapter *adapter, uint32_t enabled)
    WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
int WafexExternalCodeCacheAdapterPrepareBlockV1(
    struct WafexExternalCodeCacheAdapter *adapter, uint64_t guest_pc,
    unsigned source_length, uint32_t decoded_count, uint32_t writable_hint)
    WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
int WafexExternalCodeCacheAdapterPopulateMTrackHooks(
    struct WafexExternalCodeCacheAdapter *adapter,
    struct WafexSnapshotDispatchHooks *snapshot_hooks)
    WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
int WafexExternalCodeCacheAdapterBeginMTrackV1(
    void *opaque, uint64_t guest_pc, unsigned maximum_instruction_bytes)
    WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
int WafexExternalCodeCacheAdapterValidateMTrackV1(
    void *opaque, uint64_t guest_pc, uint32_t phase)
    WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
int WafexExternalCodeCacheAdapterPopulateHooks(
    struct WafexExternalCodeCacheAdapter *adapter,
    struct WafexPersistentDispatchHooks *out_hooks)
    WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
int WafexExternalCodeCacheAdapterPrepareBlock(
    struct WafexExternalCodeCacheAdapter *adapter, uint64_t guest_pc,
    unsigned source_length, uint32_t decoded_count,
    uint32_t writable_hint) WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
int WafexExternalCodeCacheAdapterPrepareBlockHook(
    void *opaque, uint64_t guest_pc, unsigned source_length,
    uint32_t decoded_count, uint32_t writable_hint)
    WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
int WafexExternalCodeCacheAdapterCompileSnapshot(
    void *opaque, uint64_t guest_pc, const unsigned char *x86_bytes,
    unsigned x86_length, unsigned *out_decoded, unsigned char *wasm_bytes,
    unsigned wasm_capacity, unsigned instruction_limit)
    WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
int WafexExternalCodeCacheAdapterRecordConsumedSource(
    struct WafexExternalCodeCacheAdapter *adapter, uint64_t guest_pc,
    const unsigned char *x86_bytes, unsigned x86_length,
    unsigned consumed_bytes) WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
// C2 W126/W127: paired 2-page SipHash-2-4-128 source-hash recorder forwarding wrapper.
int WafexExternalCodeCacheAdapterRecordConsumedSource2Page(
    struct WafexExternalCodeCacheAdapter *adapter, uint64_t guest_pc,
    const unsigned char *page1_bytes, unsigned page1_length,
    unsigned consumed_bytes,
    const unsigned char *page2_bytes, unsigned page2_length)
    WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
int WafexExternalCodeCacheAdapterLookupBlock(
    void *opaque, uint64_t guest_pc, unsigned limit, uint64_t *out_handle,
    uint64_t *out_table_slot, WafexSnapshotBlock *out_function,
    unsigned *out_count, unsigned *out_writable)
    WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
int WafexExternalCodeCacheAdapterLookupBlockWithSnapshot(
    void *opaque, uint64_t guest_pc, const unsigned char *snapshot,
    unsigned snapshot_length, unsigned limit, uint64_t *out_handle,
    uint64_t *out_table_slot, WafexSnapshotBlock *out_function,
    unsigned *out_count, unsigned *out_writable)
    WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
// Optional dispatcher callback after fetch has produced a permission-checked
// snapshot. Its ABI matches WafexPersistentLookupBlockWithSnapshotFn.
int WafexExternalCodeCacheAdapterLookupBlockWithSnapshotHook(
    void *opaque, uint64_t guest_pc, const unsigned char *snapshot,
    unsigned snapshot_length, unsigned limit, uint64_t *out_handle,
    uint64_t *out_table_slot, WafexSnapshotBlock *out_function,
    unsigned *out_count, unsigned *out_writable)
    WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
int WafexExternalCodeCacheAdapterInstallBlock(
    void *opaque, uint64_t guest_pc, const unsigned char *bytes, unsigned len,
    unsigned limit, unsigned writable, uint64_t *out_handle,
    uint64_t *out_table_slot, WafexSnapshotBlock *out_function,
    unsigned *out_count, unsigned *out_persistent)
    WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
void WafexExternalCodeCacheAdapterReleaseBlock(
    void *opaque, uint64_t handle, uint64_t table_slot)
    WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
int WafexExternalCodeCacheAdapterSyncInvalidation(
    void *opaque, uint64_t *out_epoch, uint32_t *out_flags)
    WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
uint32_t WafexExtCacheAdapterInvalidatePhysRange(
    void *opaque, uint64_t phys_pfn_start,
    uint64_t phys_pfn_end) WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
uint32_t WafexExtCacheAdapterInvalidatePhysRangeReasonV1(
    void *opaque, uint64_t phys_pfn_start, uint64_t phys_pfn_end,
    WafexExternalMMInvalidationReasonV1 reason)
    WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
int WafexExternalCodeCacheAdapterSetMTrackInvalidationDiagnosticsV1(
    struct WafexExternalCodeCacheAdapter *adapter, uint32_t enabled)
    WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
int WafexExternalCodeCacheAdapterReadMTrackInvalidationStatsV1(
    const struct WafexExternalCodeCacheAdapter *adapter,
    WafexExternalMMInvalidationStatsV1 *out_stats)
    WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
// Adapter-local direct-chaining gate: boolean 0/1 only. The dispatcher's
// enable_direct_chaining field is a separate bitmask (0, 2, or 3), selected by
// the dispatcher owner after PopulateHooks; do not pass that bitmask here.
int WafexExternalCodeCacheAdapterSetDirectChaining(
    struct WafexExternalCodeCacheAdapter *adapter, uint32_t enabled)
    WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
// Optional v4 fast-path binding: registers a caller-owned atomic 64-bit word
// kept in sync as (cache->epoch << 1) | (need_data_cache_flush ? 1 : 0).
// Passing NULL detaches the word cleanly with zero v3 ABI impact.
int WafexExternalCodeCacheAdapterSetInlineEpochFlags(
    struct WafexExternalCodeCacheAdapter *adapter,
    uint64_t *inline_epoch_flags) WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
// Returns a verified live target slot, or zero for Dispatcher fallback. The
// caller supplies the source handle/slot, exit index, and writable link slot.
uint32_t WafexExternalCodeCacheAdapterResolveTailTarget(
    struct WafexExternalCodeCacheAdapter *adapter, uint64_t from_handle,
    uint64_t from_table_slot, uint32_t exit_index, uint64_t target_pc,
    uint32_t *tail_cache_slot) WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
int WafexExternalCodeCacheAdapterRegisterDirectLink(
    struct WafexExternalCodeCacheAdapter *adapter, uint64_t from_handle,
    uint64_t from_table_slot, uint32_t exit_index, uint64_t target_handle,
    uint64_t target_table_slot, uint32_t *tail_cache_slot)
    WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
int WafexExternalCodeCacheAdapterResolveDirectLink(
    struct WafexExternalCodeCacheAdapter *adapter, uint64_t from_handle,
    uint64_t from_table_slot, uint32_t exit_index, uint64_t *out_target_handle,
    uint32_t *out_target_table_slot, uint64_t *out_chain_epoch)
    WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
uint64_t WafexExternalCodeCacheAdapterChainEpoch(
    const struct WafexExternalCodeCacheAdapter *adapter)
    WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
uint32_t WafexExternalCodeCacheAdapterActiveLinks(
    const struct WafexExternalCodeCacheAdapter *adapter)
    WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
// Read-only pointer to the underlying cache's unshifted atomic 64-bit
// invalidation epoch word (compatible with SnapshotDispatch's optional
// inline_tail_epoch_ptr field; single-writer mutation contract, release RMW
// with wrap-past-0). Returns NULL if adapter or cache is NULL.
#define WAFEX_EXT_CACHE_ADAPTER_HAS_TAIL_EPOCH_PTR 1
const uint64_t *WafexExternalCodeCacheAdapterTailEpochPtr(
    const struct WafexExternalCodeCacheAdapter *adapter)
    WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
#if WAFEX_EXT_CACHE_BATCH_GROUPS
// Opt-in batch-group adapter seams forwarding to WafexExtCacheInstallBatchGroup
// and WafexExtCacheBindBatchGroup (exact 0 B delta when BATCH_GROUPS=0).
// Pre-evictions during InstallBatchGroup update cache->stats.evictions so
// take_evictions reports exact evicted counts; inline_epoch_flags is refreshed
// whenever epoch advances (pre-eviction, duplicate retire, or rollback).
int WafexExternalCodeCacheAdapterInstallBatchGroup(
    struct WafexExternalCodeCacheAdapter *adapter, uint64_t as_id,
    uint64_t mode, uint64_t code_gen, uint64_t handle,
    const struct WafexExtCacheBatchMember *members, uint32_t count,
    uint32_t *out_entry_indices) WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
int WafexExternalCodeCacheAdapterBindBatchGroup(
    struct WafexExternalCodeCacheAdapter *adapter,
    const uint32_t *entry_indices,
    uint32_t count) WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
#endif
void WafexExternalCodeCacheAdapterOnDataCacheFlush(void *opaque)
    WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;
int WafexExternalCodeCacheAdapterReleaseAll(void *opaque)
    WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT;

#ifdef __cplusplus
}
#endif

#undef WAFEX_EXT_CACHE_ADAPTER_NOEXCEPT
