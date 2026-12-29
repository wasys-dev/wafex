// SPDX-License-Identifier: MIT
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "SnapshotDispatch.h"

#if defined(__has_include) && __has_include("ExternalDispatchBridge.h")
#include "ExternalDispatchBridge.h"
#define WAFEX_EXT_CACHE_HAS_DISPATCH_BRIDGE 1
#endif

#ifdef __cplusplus
extern "C" {
#endif

#ifndef WAFEX_EXT_CACHE_CAP
#ifdef WAFEX_EXT_CACHE_CAPACITY
#define WAFEX_EXT_CACHE_CAP WAFEX_EXT_CACHE_CAPACITY
#elif defined(WAFEX_EXT_CACHE_MAX_ENTRIES)
/* Opt-in alias (e.g. -DWAFEX_EXT_CACHE_MAX_ENTRIES=131072u for 128K). */
#define WAFEX_EXT_CACHE_CAP WAFEX_EXT_CACHE_MAX_ENTRIES
#else
#define WAFEX_EXT_CACHE_CAP 4096u
#endif
#endif

#ifndef WAFEX_EXT_CACHE_CAPACITY
#define WAFEX_EXT_CACHE_CAPACITY WAFEX_EXT_CACHE_CAP
#endif

#ifndef WAFEX_EXT_CACHE_HASH_CAP
#define WAFEX_EXT_CACHE_HASH_CAP (WAFEX_EXT_CACHE_CAP * 2u)
#endif

#ifndef WAFEX_EXT_CACHE_PFN_HASH_CAP
#if WAFEX_EXT_CACHE_CAP >= 65536u
#define WAFEX_EXT_CACHE_PFN_HASH_CAP (WAFEX_EXT_CACHE_CAP * 2u)
#else
#define WAFEX_EXT_CACHE_PFN_HASH_CAP WAFEX_EXT_CACHE_CAP
#endif
#endif

#ifndef WAFEX_EXT_CACHE_L1_CAP
#ifdef WAFEX_EXT_CACHE_L1_CAPACITY
#define WAFEX_EXT_CACHE_L1_CAP WAFEX_EXT_CACHE_L1_CAPACITY
#else
#define WAFEX_EXT_CACHE_L1_CAP 4096u
#endif
#endif

#ifndef WAFEX_EXT_CACHE_L1_CAPACITY
#define WAFEX_EXT_CACHE_L1_CAPACITY WAFEX_EXT_CACHE_L1_CAP
#endif

#ifndef WAFEX_EXT_CACHE_L1_WAYS
#define WAFEX_EXT_CACHE_L1_WAYS 2u
#endif

#ifndef WAFEX_EXT_CACHE_PRESENCE_CAP
#if WAFEX_EXT_CACHE_CAP >= 65536u
#define WAFEX_EXT_CACHE_PRESENCE_CAP (WAFEX_EXT_CACHE_CAP / 4u)
#else
#define WAFEX_EXT_CACHE_PRESENCE_CAP 4096u
#endif
#endif

#ifndef WAFEX_EXT_CACHE_PRESENCE_PROBE_LIMIT
#define WAFEX_EXT_CACHE_PRESENCE_PROBE_LIMIT 256u
#endif

#ifndef WAFEX_EXT_CACHE_PFN_IDX
#define WAFEX_EXT_CACHE_PFN_IDX 1u
#endif

#ifndef WAFEX_EXT_CACHE_PFN_IDX_BUCKETS
#define WAFEX_EXT_CACHE_PFN_IDX_BUCKETS WAFEX_EXT_CACHE_CAP
#endif

#ifndef WAFEX_EXT_CACHE_VA_IDX
#define WAFEX_EXT_CACHE_VA_IDX 0u
#endif

#ifndef WAFEX_EXT_CACHE_VA_IDX_BUCKETS
#define WAFEX_EXT_CACHE_VA_IDX_BUCKETS WAFEX_EXT_CACHE_CAP
#endif

#ifndef WAFEX_EXT_CACHE_VA_IDX_MAX_PAGES
#define WAFEX_EXT_CACHE_VA_IDX_MAX_PAGES 16u
#endif

#ifndef WAFEX_EXT_CACHE_AS_EPOCH
#define WAFEX_EXT_CACHE_AS_EPOCH 1u
#endif

// Experimental: retain independently owned source bytes for explicitly certified
// frame-relative singleton modules. All users of WafexExtCache must use the
// same setting (it changes the opt-in structure layout).
#ifndef WAFEX_EXT_CACHE_FRAME_PFN
#define WAFEX_EXT_CACHE_FRAME_PFN WAFEX_EXT_CACHE_AS_EPOCH
#endif
#if WAFEX_EXT_CACHE_FRAME_PFN && !WAFEX_EXT_CACHE_AS_EPOCH
#error "Frame PFN reuse requires address-space epochs"
#endif
#define WAFEX_EXT_CACHE_FRAME_SOURCE_MAX 960u
#define WAFEX_EXT_CACHE_FRAME_SETS 1024u
#define WAFEX_EXT_CACHE_FRAME_WAYS 4u
#define WAFEX_EXT_CACHE_FRAME_HANDLE_SETS 4096u
#define WAFEX_EXT_CACHE_FRAME_HANDLE_WAYS 2u

#ifndef WAFEX_EXT_CACHE_BATCH_GROUPS
#define WAFEX_EXT_CACHE_BATCH_GROUPS 0u
#endif

#ifndef WAFEX_EXT_CACHE_BATCH_MAX
#define WAFEX_EXT_CACHE_BATCH_MAX 8u
#endif

#define WAFEX_EXT_CACHE_BATCH_ROLE_SINGLE 0u
#define WAFEX_EXT_CACHE_BATCH_ROLE_HEAD 1u
#define WAFEX_EXT_CACHE_BATCH_ROLE_FOLLOWER 2u

#ifndef WAFEX_EXT_CACHE_RELEASE_BATCH
#define WAFEX_EXT_CACHE_RELEASE_BATCH 64u
#endif

#ifndef WAFEX_EXT_CACHE_SPARSE_FLUSH_MAX
#define WAFEX_EXT_CACHE_SPARSE_FLUSH_MAX 4096u
#endif

#ifndef WAFEX_EXT_CACHE_MAX_PAGES
#define WAFEX_EXT_CACHE_MAX_PAGES 2u
#endif

#ifndef WAFEX_EXT_CACHE_MAX_EVENTS
#define WAFEX_EXT_CACHE_MAX_EVENTS 256u
#endif

#ifndef WAFEX_EXT_CACHE_CHAIN_CAP
#define WAFEX_EXT_CACHE_CHAIN_CAP 0u
#endif

#ifndef WAFEX_EXT_CACHE_EVICT_CLOCK
#define WAFEX_EXT_CACHE_EVICT_CLOCK 1u
#endif

#ifndef WAFEX_EXT_CACHE_WASM_BUF
#define WAFEX_EXT_CACHE_WASM_BUF 65536u
#endif

#define WAFEX_EXT_CACHE_EMPTY 0u
#define WAFEX_EXT_CACHE_TOMBSTONE 0xffffffffu

#if defined(__cplusplus)
static_assert(WAFEX_EXT_CACHE_CAP >= 2u &&
                  (WAFEX_EXT_CACHE_CAP & (WAFEX_EXT_CACHE_CAP - 1u)) == 0u,
              "WAFEX_EXT_CACHE_CAP must be a power of 2 >= 2");
static_assert((uint64_t)WAFEX_EXT_CACHE_CAP <= 0x80000000ull,
              "WAFEX_EXT_CACHE_CAP must fit the 32-bit entry index");
static_assert(WAFEX_EXT_CACHE_HASH_CAP > WAFEX_EXT_CACHE_CAP &&
                  (WAFEX_EXT_CACHE_HASH_CAP & (WAFEX_EXT_CACHE_HASH_CAP - 1u)) == 0u,
              "WAFEX_EXT_CACHE_HASH_CAP must be a power of 2 > WAFEX_EXT_CACHE_CAP");
static_assert((uint64_t)WAFEX_EXT_CACHE_HASH_CAP <= 0x80000000ull,
              "WAFEX_EXT_CACHE_HASH_CAP must fit the 32-bit hash index");
static_assert(WAFEX_EXT_CACHE_PFN_HASH_CAP >= WAFEX_EXT_CACHE_CAP &&
                  (WAFEX_EXT_CACHE_PFN_HASH_CAP &
                   (WAFEX_EXT_CACHE_PFN_HASH_CAP - 1u)) == 0u,
              "WAFEX_EXT_CACHE_PFN_HASH_CAP must be a power of 2 >= capacity");
static_assert((uint64_t)WAFEX_EXT_CACHE_PFN_HASH_CAP <= 0x80000000ull,
              "WAFEX_EXT_CACHE_PFN_HASH_CAP must fit the 32-bit index");
static_assert(WAFEX_EXT_CACHE_MAX_PAGES <= 0xffu,
              "WAFEX_EXT_CACHE_MAX_PAGES must fit the entry page count");
static_assert(WAFEX_EXT_CACHE_L1_CAP >= 2u &&
                  (WAFEX_EXT_CACHE_L1_CAP & (WAFEX_EXT_CACHE_L1_CAP - 1u)) == 0u,
              "WAFEX_EXT_CACHE_L1_CAP must be a power of 2 >= 2");
static_assert(WAFEX_EXT_CACHE_L1_WAYS == 1u || WAFEX_EXT_CACHE_L1_WAYS == 2u,
              "WAFEX_EXT_CACHE_L1_WAYS must be 1 or 2");
static_assert(WAFEX_EXT_CACHE_L1_CAP >= 2u * WAFEX_EXT_CACHE_L1_WAYS &&
                  (WAFEX_EXT_CACHE_L1_CAP / WAFEX_EXT_CACHE_L1_WAYS &
                   (WAFEX_EXT_CACHE_L1_CAP / WAFEX_EXT_CACHE_L1_WAYS - 1u)) == 0u,
              "L1 must contain a power-of-two number of sets");
static_assert(WAFEX_EXT_CACHE_PRESENCE_CAP >= 2u &&
                  (WAFEX_EXT_CACHE_PRESENCE_CAP &
                   (WAFEX_EXT_CACHE_PRESENCE_CAP - 1u)) == 0u,
              "WAFEX_EXT_CACHE_PRESENCE_CAP must be a power of 2 >= 2");
static_assert(WAFEX_EXT_CACHE_PRESENCE_PROBE_LIMIT >= 1u,
              "WAFEX_EXT_CACHE_PRESENCE_PROBE_LIMIT must be >= 1");
static_assert(WAFEX_EXT_CACHE_PFN_IDX == 0u || WAFEX_EXT_CACHE_PFN_IDX == 1u,
              "WAFEX_EXT_CACHE_PFN_IDX must be 0 or 1");
static_assert(WAFEX_EXT_CACHE_PFN_IDX_BUCKETS >= 2u &&
                  (WAFEX_EXT_CACHE_PFN_IDX_BUCKETS &
                   (WAFEX_EXT_CACHE_PFN_IDX_BUCKETS - 1u)) == 0u,
              "WAFEX_EXT_CACHE_PFN_IDX_BUCKETS must be a power of 2 >= 2");
static_assert(WAFEX_EXT_CACHE_AS_EPOCH == 0u || WAFEX_EXT_CACHE_AS_EPOCH == 1u,
              "WAFEX_EXT_CACHE_AS_EPOCH must be 0 or 1");
static_assert(WAFEX_EXT_CACHE_BATCH_GROUPS == 0u ||
                  WAFEX_EXT_CACHE_BATCH_GROUPS == 1u,
              "WAFEX_EXT_CACHE_BATCH_GROUPS must be 0 or 1");
static_assert(WAFEX_EXT_CACHE_BATCH_MAX >= 2u &&
                  WAFEX_EXT_CACHE_BATCH_MAX <= 16u,
              "WAFEX_EXT_CACHE_BATCH_MAX must be in [2, 16]");
static_assert(WAFEX_EXT_CACHE_RELEASE_BATCH >= 1u,
              "WAFEX_EXT_CACHE_RELEASE_BATCH must be >= 1");
static_assert(WAFEX_EXT_CACHE_EVICT_CLOCK == 0u ||
                  WAFEX_EXT_CACHE_EVICT_CLOCK == 1u,
              "WAFEX_EXT_CACHE_EVICT_CLOCK must be 0 or 1");
static_assert(WAFEX_EXT_CACHE_MAX_PAGES >= 1u,
              "WAFEX_EXT_CACHE_MAX_PAGES must be >= 1");
#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
static_assert(WAFEX_EXT_CACHE_CHAIN_CAP >= 1u,
              "WAFEX_EXT_CACHE_CHAIN_CAP must be >= 1 when enabled");
#endif
#else
_Static_assert(WAFEX_EXT_CACHE_CAP >= 2u &&
                   (WAFEX_EXT_CACHE_CAP & (WAFEX_EXT_CACHE_CAP - 1u)) == 0u,
               "WAFEX_EXT_CACHE_CAP must be a power of 2 >= 2");
_Static_assert((uint64_t)WAFEX_EXT_CACHE_CAP <= 0x80000000ull,
               "WAFEX_EXT_CACHE_CAP must fit the 32-bit entry index");
_Static_assert(WAFEX_EXT_CACHE_HASH_CAP > WAFEX_EXT_CACHE_CAP &&
                   (WAFEX_EXT_CACHE_HASH_CAP & (WAFEX_EXT_CACHE_HASH_CAP - 1u)) == 0u,
               "WAFEX_EXT_CACHE_HASH_CAP must be a power of 2 > WAFEX_EXT_CACHE_CAP");
_Static_assert((uint64_t)WAFEX_EXT_CACHE_HASH_CAP <= 0x80000000ull,
               "WAFEX_EXT_CACHE_HASH_CAP must fit the 32-bit hash index");
_Static_assert(WAFEX_EXT_CACHE_PFN_HASH_CAP >= WAFEX_EXT_CACHE_CAP &&
                   (WAFEX_EXT_CACHE_PFN_HASH_CAP &
                    (WAFEX_EXT_CACHE_PFN_HASH_CAP - 1u)) == 0u,
               "WAFEX_EXT_CACHE_PFN_HASH_CAP must be a power of 2 >= capacity");
_Static_assert((uint64_t)WAFEX_EXT_CACHE_PFN_HASH_CAP <= 0x80000000ull,
               "WAFEX_EXT_CACHE_PFN_HASH_CAP must fit the 32-bit index");
_Static_assert(WAFEX_EXT_CACHE_MAX_PAGES <= 0xffu,
               "WAFEX_EXT_CACHE_MAX_PAGES must fit the entry page count");
_Static_assert(WAFEX_EXT_CACHE_L1_CAP >= 2u &&
                   (WAFEX_EXT_CACHE_L1_CAP & (WAFEX_EXT_CACHE_L1_CAP - 1u)) == 0u,
               "WAFEX_EXT_CACHE_L1_CAP must be a power of 2 >= 2");
_Static_assert(WAFEX_EXT_CACHE_L1_WAYS == 1u || WAFEX_EXT_CACHE_L1_WAYS == 2u,
               "WAFEX_EXT_CACHE_L1_WAYS must be 1 or 2");
_Static_assert(WAFEX_EXT_CACHE_L1_CAP >= 2u * WAFEX_EXT_CACHE_L1_WAYS &&
                   (WAFEX_EXT_CACHE_L1_CAP / WAFEX_EXT_CACHE_L1_WAYS &
                    (WAFEX_EXT_CACHE_L1_CAP / WAFEX_EXT_CACHE_L1_WAYS - 1u)) == 0u,
               "L1 must contain a power-of-two number of sets");
_Static_assert(WAFEX_EXT_CACHE_PRESENCE_CAP >= 2u &&
                   (WAFEX_EXT_CACHE_PRESENCE_CAP &
                    (WAFEX_EXT_CACHE_PRESENCE_CAP - 1u)) == 0u,
               "WAFEX_EXT_CACHE_PRESENCE_CAP must be a power of 2 >= 2");
_Static_assert(WAFEX_EXT_CACHE_PRESENCE_PROBE_LIMIT >= 1u,
               "WAFEX_EXT_CACHE_PRESENCE_PROBE_LIMIT must be >= 1");
_Static_assert(WAFEX_EXT_CACHE_PFN_IDX == 0u || WAFEX_EXT_CACHE_PFN_IDX == 1u,
               "WAFEX_EXT_CACHE_PFN_IDX must be 0 or 1");
_Static_assert(WAFEX_EXT_CACHE_PFN_IDX_BUCKETS >= 2u &&
                   (WAFEX_EXT_CACHE_PFN_IDX_BUCKETS &
                    (WAFEX_EXT_CACHE_PFN_IDX_BUCKETS - 1u)) == 0u,
               "WAFEX_EXT_CACHE_PFN_IDX_BUCKETS must be a power of 2 >= 2");
_Static_assert(WAFEX_EXT_CACHE_AS_EPOCH == 0u || WAFEX_EXT_CACHE_AS_EPOCH == 1u,
               "WAFEX_EXT_CACHE_AS_EPOCH must be 0 or 1");
_Static_assert(WAFEX_EXT_CACHE_BATCH_GROUPS == 0u ||
                   WAFEX_EXT_CACHE_BATCH_GROUPS == 1u,
               "WAFEX_EXT_CACHE_BATCH_GROUPS must be 0 or 1");
_Static_assert(WAFEX_EXT_CACHE_BATCH_MAX >= 2u &&
                   WAFEX_EXT_CACHE_BATCH_MAX <= 16u,
               "WAFEX_EXT_CACHE_BATCH_MAX must be in [2, 16]");
_Static_assert(WAFEX_EXT_CACHE_RELEASE_BATCH >= 1u,
               "WAFEX_EXT_CACHE_RELEASE_BATCH must be >= 1");
_Static_assert(WAFEX_EXT_CACHE_EVICT_CLOCK == 0u ||
                   WAFEX_EXT_CACHE_EVICT_CLOCK == 1u,
               "WAFEX_EXT_CACHE_EVICT_CLOCK must be 0 or 1");
_Static_assert(WAFEX_EXT_CACHE_MAX_PAGES >= 1u,
               "WAFEX_EXT_CACHE_MAX_PAGES must be >= 1");
#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
_Static_assert(WAFEX_EXT_CACHE_CHAIN_CAP >= 1u,
               "WAFEX_EXT_CACHE_CHAIN_CAP must be >= 1 when enabled");
#endif
#endif

// ABI-compatible fallback when ExternalDispatchBridge.h is not in the include path.
#if !defined(WAFEX_EXT_CACHE_HAS_DISPATCH_BRIDGE)
#define WAFEX_PERSISTENT_DISPATCH_HOOKS_VERSION 2u

enum WafexPersistentBlockResult {
  WafexPersistentBlockError = -1,
  WafexPersistentBlockMiss = 0,
  WafexPersistentBlockReady = 1,
  WafexPersistentBlockNeedPage = 2,
};

enum WafexPersistentSyncFlags {
  WafexPersistentNeedDataCacheFlush = 1u << 0,
};

typedef int (*WafexPersistentLookupBlockFn)(
    void *opaque, uint64_t guest_pc, unsigned limit, uint64_t *out_handle,
    uint64_t *out_table_slot, WafexSnapshotBlock *out_fn,
    unsigned *out_count, unsigned *out_writable);
typedef int (*WafexPersistentInstallBlockFn)(
    void *opaque, uint64_t guest_pc, const unsigned char *bytes, unsigned len,
    unsigned limit, unsigned writable, uint64_t *out_handle,
    uint64_t *out_table_slot, WafexSnapshotBlock *out_fn,
    unsigned *out_count, unsigned *out_persistent);
typedef void (*WafexPersistentReleaseBlockFn)(
    void *opaque, uint64_t handle, uint64_t table_slot);
typedef int (*WafexPersistentReleaseAllFn)(void *opaque);
typedef int (*WafexPersistentSyncInvalidationFn)(
    void *opaque, uint64_t *out_epoch, uint32_t *out_flags);
typedef void (*WafexPersistentDataCacheFlushFn)(void *opaque);
typedef int (*WafexPersistentBindDirectChainingFn)(
    void *opaque, void *frame, uint64_t epoch);
typedef void (*WafexPersistentCacheDirectTargetFn)(
    void *opaque, uint64_t guest_pc, uint64_t handle, uint64_t table_slot,
    uint64_t epoch_before, uint64_t epoch_after);

struct WafexPersistentDispatchStats {
  uint64_t cache_hits;
  uint64_t cache_misses;
  uint64_t transient_single_steps;
  uint64_t invalidation_drains;
  uint64_t order_b_flushes;
};

struct WafexPersistentDispatchHooks {
  uint32_t version;
  uint32_t struct_size;
  void *opaque;
  WafexPersistentLookupBlockFn lookup_block;
  WafexPersistentInstallBlockFn install_block;
  WafexPersistentReleaseBlockFn release_block;
  WafexPersistentReleaseAllFn release_all;
  WafexPersistentSyncInvalidationFn sync_invalidation;
  WafexPersistentDataCacheFlushFn on_data_cache_flush;
  WafexPersistentBindDirectChainingFn bind_direct_chaining;
  WafexPersistentCacheDirectTargetFn cache_direct_target;
  uint32_t enable_direct_chaining;
  uint32_t reserved;
  struct WafexPersistentDispatchStats *stats;
};
#endif

// Values match WafexExternalInvalidationKind / kwfex_inv_kind.
enum WafexExtCacheInvKind {
  WafexExtCacheInvAsSwitch = 1u,
  WafexExtCacheInvFlushAll = 2u,
  WafexExtCacheInvFlushRange = 3u,
  WafexExtCacheInvWritableAlias = 4u,
  WafexExtCacheInvKernelWrite = 5u,
  WafexExtCacheInvOverflow = 6u,
  // Opt-in pure-mapping unbind: clears all virtual-to-physical bindings,
  // L1, and direct links, bumps epoch with release semantics, and retires
  // all non-RO/writable entries, while preserving clean RO PFN-indexed
  // entries when physical RAM bytes are known unchanged.
  WafexExtCacheInvUnbindAllMappings = 7u,
  // Opt-in rebindable wildcard kernel-write unbind (C3 W148): clears all
  // virtual-to-physical bindings, L1, and direct links, bumps epoch and
  // chain_epoch with release semantics, retires ALL non-RO/writable entries
  // AND all 2-page entries lacking full page-1 SipHash coverage (C3 W147),
  // and retains clean RO singletons strictly unbound for live 128-bit
  // SipHash-2-4 re-verification. Hard InvKernelWrite(0), InvOverflow,
  // InvFlushAll, and unknown kinds remain fail-closed flush_all_entries().
  WafexExtCacheInvKernelWriteRebindable = 8u,
};
#define WAFEX_EXT_CACHE_HAS_UNBIND_ALL_MAPPINGS 1
#define WAFEX_EXT_CACHE_HAS_KERNEL_WRITE_REBINDABLE 1

// 56-byte layout matching WafexExternalInvalidationEvent / kwfex_glue_event.
struct WafexExtCacheInvEvent {
  uint64_t seq;
  uint64_t as_id;
  uint64_t pgd;
  uint64_t va_start;
  uint64_t va_end;
  uint64_t phys_pfn;
  uint32_t kind;
  uint32_t _pad;
};

// 32-byte layout matching WafexExternalCachePage.
struct WafexExtCachePage {
  uint64_t guest_page_base;
  uint64_t phys_pfn;
  uint64_t page_generation;
  uint32_t writable;
  uint32_t reserved;
};

// Thin platform glue callbacks supplied by the host kernel.
// wafex owns all lookup, reuse, eviction, and invalidation policy.
struct WafexExtCacheGlue {
  void *user_data;

  // Drain pending invalidation events and return current (as_id, code_gen).
  // Returns 0 on success, nonzero on error.
  int (*poll_invalidation)(
      void *user_data, struct WafexExtCacheInvEvent *out_events,
      uint32_t max_events, uint32_t *out_count, uint32_t *out_overflowed,
      uint64_t *out_as_id, uint64_t *out_global_code_gen);

  // Optional: compile raw x86 snapshot bytes into Wasm64 module bytes before
  // calling install_module. When non-null, WafexExtCacheInstallBlock treats
  // its `bytes, len` input as x86 guest code and never passes raw x86 bytes to
  // install_module.
  // Returns:
  //   > 0  : compiled Wasm byte length written to out_wasm (<= out_cap)
  //   == -1: need next page (cross-page instruction); no slot/cache mutation
  //   == 0 : compilation error (or negative != -1)
  int (*compile_snapshot)(
      void *user_data, uint64_t guest_pc, const uint8_t *x86_bytes,
      uint32_t x86_len, uint32_t limit, uint32_t *out_decoded,
      uint8_t *out_wasm, uint32_t out_cap);

  // Optional: resolve a guest virtual address to its physical PFN when
  // PrepareBlock was not called explicitly. Returns nonzero if mapped.
  int (*resolve_pfn)(void *user_data, uint64_t guest_va, uint64_t *out_pfn);

  // Install compiled Wasm module bytes into a callable table slot.
  // Returns nonzero on success and populates out_handle, out_table_slot, out_fn.
  // (Adapters wrapping kwfex_glue_install_module return status == SLOT_OK.)
  int (*install_module)(
      void *user_data, const uint8_t *bytes, uint32_t len,
      uint64_t *out_handle, uint64_t *out_table_slot,
      WafexSnapshotBlock *out_fn);

  // Optional: validate a handle and return its live callable slot/function.
  // installed_table_slot is the slot captured with the handle at install
  // time. Return it unchanged after handle validation; never infer it from the
  // function pointer. Returns nonzero if live, 0 if stale or released.
  int (*resolve_slot)(
      void *user_data, uint64_t handle, uint64_t installed_table_slot,
      uint64_t *out_table_slot, WafexSnapshotBlock *out_fn);

  // Release a batch of retired handles. Returns nonzero on success.
  int (*release_batch)(
      void *user_data, const uint64_t *handles, uint32_t count,
      uint32_t *out_released);

  // Release all host-owned module slots during teardown. Returns nonzero on success.
  int (*release_all)(void *user_data);

  // Optional: flush host data/instruction cache for Order-B self-modifying code.
  void (*flush_data_cache)(void *user_data);

  // Optional: bump global tail-chaining epoch BEFORE retiring or reusing any slot.
  void (*bump_tail_epoch)(void *user_data);
};

struct WafexExtCacheStats {
  uint64_t hits;
  uint64_t misses;
  uint64_t installs;
  uint64_t compiles;
  uint64_t compile_errors;
  uint64_t need_pages;
  uint64_t install_retries;
  uint64_t install_rollbacks;
  uint64_t evictions;
  uint64_t invalidations;
  uint64_t stale_replaces;
  uint64_t duplicate_retires;
  uint64_t order_b_flushes;
  uint64_t single_step_bypasses;
  uint64_t release_batches;
  uint64_t released_handles;
  uint64_t active;
  uint64_t phys_inval_fast_skips;
  uint64_t phys_inval_scans;
  uint64_t phys_inval_evictions;
  uint64_t alias_inval_fast_skips;
  uint64_t alias_inval_scans;
  uint64_t va_inval_fast_skips;
  uint64_t va_inval_scans;
  uint64_t range_inval_evictions;
  uint64_t flush_all_evictions;
  uint64_t l1_hits;
  uint64_t l1_misses;
  // Successful single-owner reuse of a retained PFN-backed RO entry.
  uint64_t pfn_rebind_hits;
#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
  uint64_t active_links;
#endif
  // Cross-process RO rebind telemetry (C1 W88; pair with pfn_rebind_hits).
  uint64_t unbind_all_calls;
  uint64_t rebind_hash_mismatches;
  uint64_t rebind_perm_or_mode_rejects;
#ifndef WAFEX_EXT_CACHE_DIAG_PC_SHIFT
#define WAFEX_EXT_CACHE_DIAG_PC_SHIFT 0
#endif
#if WAFEX_EXT_CACHE_DIAG_PC_SHIFT
  // Opt-in diagnostic: pfn_hash misses where an unbound entry shares the exact
  // PFN(s), mode, code_gen, and page offset, differing only in guest_pc VA.
  uint64_t pfn_hash_miss_pc_shifted_same_pfn;
#endif
};

struct WafexExtCacheEntry {
  uint64_t as_id;
  uint64_t mode;
  uint64_t guest_pc;
  uint64_t code_gen;
  uint64_t handle;
  uint64_t table_slot;
  WafexSnapshotBlock fn;
  uint64_t phys_pfn[WAFEX_EXT_CACHE_MAX_PAGES];
  uint64_t page_generation[WAFEX_EXT_CACHE_MAX_PAGES];
  uint64_t source_hash_lo;
  uint64_t source_hash_hi;
  uint16_t count;
  uint8_t writable;
  uint8_t page_count;
  uint16_t source_len;
  // Proven exact decoded/consumed byte span [1, source_len] for prefix SipHash.
  // 0 means unproven: callers MUST hash the full source_len (fail closed).
  uint16_t hash_len;
  uint8_t valid;
  uint8_t ref_bit;
  uint8_t source_hash_valid;
  uint8_t bound_to_asid;
#if WAFEX_EXT_CACHE_BATCH_GROUPS
  // Reuses trailing alignment padding (offset 116, sizeof remains 120 B).
  uint8_t batch_role;
#endif
#if WAFEX_EXT_CACHE_FRAME_PFN
  // Captured only for a prepared, single-page, read-only installation.
  uint8_t frame_ro;
  // Only a newly installed module can receive a compiler certificate.
  uint8_t frame_fresh;
#endif
};

// Set-associative lookup front cache. The entry index is only a hint: lookups
// also validate the current entry key, code generation, page PFNs and page
// generations before returning a handle. L1_CAP counts lines, not sets.
struct WafexExtCacheL1Entry {
  uint64_t as_id;
  uint64_t mode;
  uint64_t guest_pc;
  uint64_t generation;
  uint32_t entry_index;
  uint32_t valid;
};

struct WafexExtCachePrepared {
  uint64_t as_id;
  uint64_t mode;
  uint64_t guest_pc;
  uint64_t code_gen;
  struct WafexExtCachePage pages[WAFEX_EXT_CACHE_MAX_PAGES];
  uint32_t page_count;
  uint32_t block_count;
  uint32_t effective_writable;
  uint32_t need_data_cache_flush;
  uint32_t source_len;
  uint32_t source_hash_valid;
  uint64_t source_hash_lo;
  uint64_t source_hash_hi;
  const unsigned char *source_ptr;
  uint64_t source_invalidation_serial;
  uint8_t valid;
  uint8_t source_hash_from_lookup;
  uint16_t proven_hash_len;
  uint8_t _pad[4];
};

// An opt-in direct TailCache edge. Handles carry the module generation and
// table slots are copied from the successful install; the writable slot
// points at a dispatcher-owned 32-bit direct-link slot and is cleared to zero
// before either endpoint can be retired or its module slot reused.
struct WafexExtCacheDirectLink {
  uint64_t from_handle;
  uint64_t target_handle;
  uint32_t from_table_slot;
  uint32_t target_table_slot;
  uint32_t from_entry_index;
  uint32_t target_entry_index;
  uint32_t exit_index;
  uint32_t *tail_cache_slot;
  uint8_t valid;
  uint8_t _pad[7];
};

#if WAFEX_EXT_CACHE_FRAME_PFN
// Each record owns its complete source window. A record is only a candidate;
// its entry identity and all current mapping permissions are checked again.
struct WafexExtCacheFrameCert {
  uint64_t handle;
  uint64_t table_slot;
  uint32_t entry_index;
  uint32_t source_length;
  unsigned char source[WAFEX_EXT_CACHE_FRAME_SOURCE_MAX];
};
#endif

struct WafexExtCache {
  struct WafexExtCacheGlue glue;
  struct WafexExtCacheEntry entries[WAFEX_EXT_CACHE_CAP];
  uint32_t hash[WAFEX_EXT_CACHE_HASH_CAP];
  // Secondary index for immutable page-backed content. A retained entry has
  // exactly one owning address space; a validated fetch may rebind that owner.
  uint32_t pfn_hash[WAFEX_EXT_CACHE_PFN_HASH_CAP];
  struct WafexExtCacheL1Entry l1[WAFEX_EXT_CACHE_L1_CAP];
#if WAFEX_EXT_CACHE_L1_WAYS == 2u
  uint8_t l1_mru[WAFEX_EXT_CACHE_L1_CAP / WAFEX_EXT_CACHE_L1_WAYS];
#endif
  // 8-bit saturating presence counters trade occasional conservative scans
  // for an exact no-false-negative fast skip. A saturated bucket is sticky
  // until a full flush, so retirement cannot accidentally clear a collision.
  uint8_t pfn_presence[WAFEX_EXT_CACHE_PRESENCE_CAP];
  uint8_t va_presence[WAFEX_EXT_CACHE_PRESENCE_CAP];
  uint8_t va_presence2[WAFEX_EXT_CACHE_PRESENCE_CAP];
#if WAFEX_EXT_CACHE_PFN_IDX
  // Exact O(1) doubly-linked physical-PFN bucket index. Lives outside
  // WafexExtCacheEntry so entry size stays fixed at 120 bytes.
  uint32_t pfn_idx_head[WAFEX_EXT_CACHE_PFN_IDX_BUCKETS];
  uint32_t pfn_idx_next[WAFEX_EXT_CACHE_CAP * WAFEX_EXT_CACHE_MAX_PAGES];
  uint32_t pfn_idx_prev[WAFEX_EXT_CACHE_CAP * WAFEX_EXT_CACHE_MAX_PAGES];
#endif
#if WAFEX_EXT_CACHE_VA_IDX
  // Opt-in exact O(1) doubly-linked virtual-page bucket index (default 0u).
  // Lives outside WafexExtCacheEntry so entry size stays fixed at 120 bytes.
  uint32_t va_idx_head[WAFEX_EXT_CACHE_VA_IDX_BUCKETS];
  uint32_t va_idx_next[WAFEX_EXT_CACHE_CAP * WAFEX_EXT_CACHE_MAX_PAGES];
  uint32_t va_idx_prev[WAFEX_EXT_CACHE_CAP * WAFEX_EXT_CACHE_MAX_PAGES];
#endif
#if WAFEX_EXT_CACHE_AS_EPOCH
  // O(1) address-space epoch stamps for hash[] and entries[]. Lives outside
  // WafexExtCacheEntry so entry size stays fixed at 120 bytes.
  uint32_t hash_as_epoch[WAFEX_EXT_CACHE_HASH_CAP];
  uint32_t entry_as_epoch[WAFEX_EXT_CACHE_CAP];
  uint32_t as_epoch;
  uint32_t non_ro_active;
#ifndef WAFEX_EXT_CACHE_NON_RO_RING_CAP
#define WAFEX_EXT_CACHE_NON_RO_RING_CAP 1024u
#endif
  // Compact lazy index of non-RO entry slots installed since the last
  // switch_address_space(), avoiding O(active_hi) scans when only a few non-RO
  // blocks exist. Overflow falls back cleanly to the full O(active_hi) scan.
  uint32_t non_ro_ring[WAFEX_EXT_CACHE_NON_RO_RING_CAP];
  uint32_t non_ro_len;
  uint32_t non_ro_overflow;
#endif
  struct WafexExtCacheInvEvent event_buf[WAFEX_EXT_CACHE_MAX_EVENTS];
  uint64_t pending_release[WAFEX_EXT_CACHE_RELEASE_BATCH];
  uint32_t pending_release_count;
  uint32_t tombstones;
  uint32_t pfn_tombstones;
  uint32_t clock_hand;
  uint32_t active;
  uint32_t active_hi;
  uint32_t sparse_count;
  uint32_t enabled;
  uint32_t sparse_valid;
  uint32_t sparse_slots[WAFEX_EXT_CACHE_SPARSE_FLUSH_MAX];
  uint64_t epoch;
  uint64_t invalidation_serial;
  uint64_t l1_generation;
  uint64_t last_as_id;
  uint64_t last_code_gen;
  uint8_t have_epoch;
  uint8_t need_data_cache_flush;
  uint8_t force_single_step;
  uint8_t _pad1[5];
  struct WafexExtCachePrepared prepared;
#if WAFEX_EXT_CACHE_BATCH_GROUPS
  // 1-based circular sibling ring linking co-compiled entries that share one
  // module handle (0 = singleton). Uses WafexExtCacheEntry::batch_role.
  uint32_t batch_next[WAFEX_EXT_CACHE_CAP];
  // Count of live entries currently linked into a multi-entry batch group.
  // Keeps switch_address_space() O(1) when zero batch groups are active.
  uint32_t batch_active;
#endif
#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
  struct WafexExtCacheDirectLink direct_links[WAFEX_EXT_CACHE_CHAIN_CAP];
#endif
  struct WafexExtCacheStats stats;
#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
  uint64_t chain_epoch;
  uint32_t active_links;
  uint32_t chain_enabled;
#endif
  uint64_t last_reported_evictions;
  uint8_t wasm_buf[WAFEX_EXT_CACHE_WASM_BUF];
  // Optional, per-cache experiment. Revocation always discards executable
  // authority. Only a new, full-window snapshot can revive a detached slot.
#define WAFEX_EXT_CACHE_RECHECK_BATCH_V1 1
  uint32_t recheck_batch;
  uint64_t detached_batches;
  uint64_t rechecked_slots;
#if WAFEX_EXT_CACHE_FRAME_PFN
  struct WafexExtCacheFrameCert frame_certs[WAFEX_EXT_CACHE_FRAME_SETS]
                                           [WAFEX_EXT_CACHE_FRAME_WAYS];
  // 1-based certificate positions, for removing a released handle in O(1).
  uint32_t frame_handles[WAFEX_EXT_CACHE_FRAME_HANDLE_SETS]
                        [WAFEX_EXT_CACHE_FRAME_HANDLE_WAYS];
  uint32_t frame_cert_count;
  uint64_t frame_cert_admissions;
  uint64_t frame_cert_evictions;
  uint64_t frame_rebind_hits;
  uint64_t frame_byte_misses;
#endif
};

#ifdef __cplusplus
#define WAFEX_EXT_CACHE_NOEXCEPT noexcept
#else
#define WAFEX_EXT_CACHE_NOEXCEPT
#endif

void WafexExtCacheInit(struct WafexExtCache *cache,
                       const struct WafexExtCacheGlue *glue)
    WAFEX_EXT_CACHE_NOEXCEPT;
void WafexExtCacheSetEnabled(struct WafexExtCache *cache, uint32_t enabled)
    WAFEX_EXT_CACHE_NOEXCEPT;
int WafexExtCachePrepareBlock(
    struct WafexExtCache *cache, uint64_t as_id, uint64_t mode,
    uint64_t guest_pc, uint64_t global_code_gen,
    const struct WafexExtCachePage *pages, uint32_t page_count,
    uint32_t block_count, uint32_t effective_writable,
    uint32_t need_data_cache_flush) WAFEX_EXT_CACHE_NOEXCEPT;

int WafexExtCachePopulateHooks(
    struct WafexExtCache *cache,
    struct WafexPersistentDispatchHooks *out_hooks) WAFEX_EXT_CACHE_NOEXCEPT;
int WafexExtCacheBindDispatchBridge(
    struct WafexExtCache *cache,
    struct WafexPersistentDispatchHooks *out_hooks) WAFEX_EXT_CACHE_NOEXCEPT;

int WafexExtCacheLookupBlock(
    void *opaque, uint64_t guest_pc, unsigned limit, uint64_t *out_handle,
    uint64_t *out_table_slot, WafexSnapshotBlock *out_fn,
    unsigned *out_count, unsigned *out_writable) WAFEX_EXT_CACHE_NOEXCEPT;
// Content-bearing lookup for callers that already fetched and permission
// checked the current bytes. This enables validated PFN-backed cross-AS reuse.
int WafexExtCacheLookupBlockWithSnapshot(
    void *opaque, uint64_t guest_pc, unsigned limit,
    const unsigned char *snapshot, unsigned snapshot_length,
    uint64_t *out_handle, uint64_t *out_table_slot, WafexSnapshotBlock *out_fn,
    unsigned *out_count, unsigned *out_writable) WAFEX_EXT_CACHE_NOEXCEPT;
// Trusted compiler/installer only: call immediately after the exact module has
// been freshly installed at (as_id, mode, guest_pc), with its returned handle
// and table slot. The caller certifies that the module reads its entry PC from
// the current frame and has no other dependence on the original guest PC.
// source must be the complete, unchanged guest byte window used to compile
// that module, not a new fetch or a hash. No guest view is retained. Returns 0
// if disabled, stale, unsupported, or inconsistent. Never infer this proof
// from a module tag or short fingerprint alone.
int WafexExtCacheCertifyFrameRelative(
    struct WafexExtCache *cache, uint64_t as_id, uint64_t mode,
    uint64_t guest_pc, uint64_t handle, uint64_t table_slot,
    const unsigned char *source, unsigned source_length)
    WAFEX_EXT_CACHE_NOEXCEPT;
int WafexExtCacheRecordPreparedSource(
    struct WafexExtCache *cache, uint64_t guest_pc,
    const unsigned char *source, unsigned source_length)
    WAFEX_EXT_CACHE_NOEXCEPT;
// Records SipHash-2-4-128 over [0, consumed_bytes) when 1 <= consumed_bytes <=
// source_length (compiler-proven exact high-water mark from WafexGetLastDecodedBytes).
// Passing 0 or > source_length fails closed to hashing the full source_length.
int WafexExtCacheRecordPreparedSourceExact(
    struct WafexExtCache *cache, uint64_t guest_pc,
    const unsigned char *source, unsigned source_length,
    unsigned consumed_bytes) WAFEX_EXT_CACHE_NOEXCEPT;
// C2 W126: domain-separated 2-page SipHash-2-4-128 tag stored in source_hash_valid.
// 0 = missing, 1 = single-page (C3 W147 rules apply), 2 = proven page-0 + full page-1.
#define WAFEX_EXT_CACHE_SOURCE_HASH_2PAGE 2u
int WafexExtCacheRecordPreparedSource2Page(
    struct WafexExtCache *cache, uint64_t guest_pc,
    const unsigned char *page1_bytes, unsigned page1_length,
    unsigned consumed_bytes,
    const unsigned char *page2_bytes, unsigned page2_length)
    WAFEX_EXT_CACHE_NOEXCEPT;
// Resolve the entry associated with the current prepared key after a ready
// lookup. Uses the set-associative L1 when valid and confirms handle, slot,
// code generation, and every prepared page dependency.
const struct WafexExtCacheEntry *WafexExtCacheFindPreparedEntry(
    struct WafexExtCache *cache, uint64_t as_id, uint64_t mode,
    uint64_t guest_pc, uint64_t handle,
    uint64_t table_slot) WAFEX_EXT_CACHE_NOEXCEPT;
int WafexExtCacheInstallBlock(
    void *opaque, uint64_t guest_pc, const unsigned char *bytes, unsigned len,
    unsigned limit, unsigned writable, uint64_t *out_handle,
    uint64_t *out_table_slot, WafexSnapshotBlock *out_fn,
    unsigned *out_count, unsigned *out_persistent) WAFEX_EXT_CACHE_NOEXCEPT;
void WafexExtCacheReleaseBlock(void *opaque, uint64_t handle,
                               uint64_t table_slot) WAFEX_EXT_CACHE_NOEXCEPT;
int WafexExtCacheSyncInvalidation(void *opaque, uint64_t *out_epoch,
                                  uint32_t *out_flags) WAFEX_EXT_CACHE_NOEXCEPT;
void WafexExtCacheOnDataCacheFlush(void *opaque) WAFEX_EXT_CACHE_NOEXCEPT;
int WafexExtCacheReleaseAll(void *opaque) WAFEX_EXT_CACHE_NOEXCEPT;
// Retire one live entry using the cache's clock policy and synchronously
// release its slot before a caller retries a full external slot pool.
int WafexExtCacheEvictOne(struct WafexExtCache *cache)
    WAFEX_EXT_CACHE_NOEXCEPT;

// Invalidate all live entries whose recorded physical page(s) fall in
// [phys_pfn_start, phys_pfn_end). Bumps the tail-chaining epoch before
// retiring any slot and flushes pending batch releases. Returns retired count.
uint32_t WafexExtCacheInvalidatePhysRange(
    struct WafexExtCache *cache, uint64_t phys_pfn_start,
    uint64_t phys_pfn_end) WAFEX_EXT_CACHE_NOEXCEPT;

// Unbind all virtual mappings while preserving clean RO PFN-indexed entries
// (same safety contract as WafexExtCacheInvUnbindAllMappings). Non-RO/writable
// entries are retired strictly, L1 and direct links are cleared, and epoch is
// bumped with release semantics.
void WafexExtCacheUnbindAllMappings(struct WafexExtCache *cache)
    WAFEX_EXT_CACHE_NOEXCEPT;

#if WAFEX_EXT_CACHE_BATCH_GROUPS
struct WafexExtCacheBatchMember {
  uint64_t guest_pc;
  uint64_t table_slot;
  WafexSnapshotBlock fn;
  uint32_t count; // decoded guest instruction count in [1, 0xffff]
  uint32_t len;   // guest code byte length (used for fallback PFN resolution)
  struct WafexExtCachePage pages[WAFEX_EXT_CACHE_MAX_PAGES];
  uint32_t page_count;
  uint32_t writable;
  uint64_t source_hash_lo;
  uint64_t source_hash_hi;
  uint32_t source_len;
  uint8_t source_hash_valid;
};

// Link count in [2, WAFEX_EXT_CACHE_BATCH_MAX] live singleton entries sharing
// the exact same module handle into one atomic sibling group.
int WafexExtCacheBindBatchGroup(struct WafexExtCache *cache,
                                const uint32_t *entry_indices,
                                uint32_t count) WAFEX_EXT_CACHE_NOEXCEPT;

// Atomically install a pre-compiled multi-entry batch group sharing one module
// handle (count in [2, WAFEX_EXT_CACHE_BATCH_MAX]). Retires any matching live
// duplicates and pre-evicts until active + count <= WAFEX_EXT_CACHE_CAP BEFORE
// inserting any sibling so allocate_entry_slot() can never evict a half-inserted
// sibling. Integrates with pfn_hash, pfn_idx, sparse_slots (ROLE_HEAD dedup),
// AS_EPOCH, and tail_epoch.
// Ownership contract:
//   - Returns 1: cache owns `handle` and linked all `count` siblings.
//   - Returns 0: atomic rollback completed (no partial siblings left); if
//     `cache != 0 && handle != 0`, `handle` is queued and flushed for release
//     exactly once.
int WafexExtCacheInstallBatchGroup(
    struct WafexExtCache *cache, uint64_t as_id, uint64_t mode,
    uint64_t code_gen, uint64_t handle,
    const struct WafexExtCacheBatchMember *members, uint32_t count,
    uint32_t *out_entry_indices) WAFEX_EXT_CACHE_NOEXCEPT;

uint32_t WafexExtCacheBatchGroupSize(const struct WafexExtCache *cache,
                                     uint32_t entry_index)
    WAFEX_EXT_CACHE_NOEXCEPT;
// Atomically retire entry_index and all siblings in its batch group, bumping
// epoch once before clearing slots and releasing the shared handle once.
uint32_t WafexExtCacheRetireGroup(struct WafexExtCache *cache,
                                  uint32_t entry_index)
    WAFEX_EXT_CACHE_NOEXCEPT;
#endif

// Direct chaining is opt-in. A caller passes the address of its writable
// direct-link slot field; zero is the Dispatcher fallback. Registration
// validates both live generation-safe handles and their installed table slots.
int WafexExtCacheChainSetEnabled(struct WafexExtCache *cache, uint32_t enabled)
    WAFEX_EXT_CACHE_NOEXCEPT;
int WafexExtCacheChainRegister(
    struct WafexExtCache *cache, uint64_t from_handle,
    uint64_t from_table_slot, uint32_t exit_index, uint64_t target_handle,
    uint64_t target_table_slot, uint32_t *tail_cache_slot)
    WAFEX_EXT_CACHE_NOEXCEPT;
// Mode-3 adapter variants use entry indices already validated by the
// prepared lookup, avoiding a full-pool handle scan on the dispatch hot path.
int WafexExtCacheChainFindEntry(
    const struct WafexExtCache *cache, uint64_t handle, uint64_t table_slot,
    uint32_t *out_entry_index) WAFEX_EXT_CACHE_NOEXCEPT;
int WafexExtCacheChainRegisterEntries(
    struct WafexExtCache *cache, uint32_t from_entry_index,
    uint32_t target_entry_index, uint32_t exit_index,
    uint32_t *tail_cache_slot) WAFEX_EXT_CACHE_NOEXCEPT;
int WafexExtCacheChainClearSlot(
    struct WafexExtCache *cache, uint64_t from_handle,
    uint64_t from_table_slot, uint32_t exit_index,
    uint32_t *tail_cache_slot) WAFEX_EXT_CACHE_NOEXCEPT;
int WafexExtCacheChainResolve(
    struct WafexExtCache *cache, uint64_t from_handle,
    uint64_t from_table_slot, uint32_t exit_index, uint64_t *out_target_handle,
    uint32_t *out_target_table_slot, uint64_t *out_chain_epoch)
    WAFEX_EXT_CACHE_NOEXCEPT;
uint32_t WafexExtCacheChainClearAll(struct WafexExtCache *cache)
    WAFEX_EXT_CACHE_NOEXCEPT;
uint64_t WafexExtCacheChainGetEpoch(const struct WafexExtCache *cache)
    WAFEX_EXT_CACHE_NOEXCEPT;
uint32_t WafexExtCacheChainGetActive(const struct WafexExtCache *cache)
    WAFEX_EXT_CACHE_NOEXCEPT;
// Read-only pointer to the cache's unshifted monotonic 64-bit invalidation
// epoch word (low 32 bits read by generated blocks for inline WasmTailCache
// checks). Single-writer serialization contract: callers serialize cache
// mutations; bump_epoch() advances this word with release-semantic atomic RMW
// (__atomic_add_fetch, wrapping past 0) before retiring or releasing any slot.
// Returns NULL if cache is NULL.
const uint64_t *WafexExtCacheGetTailEpochPtr(
    const struct WafexExtCache *cache) WAFEX_EXT_CACHE_NOEXCEPT;

#if defined(WAFEX_EXT_CACHE_HAS_DISPATCH_BRIDGE) && \
    defined(WAFEX_PERSISTENT_DISPATCH_HOOKS_VERSION) && \
    (WAFEX_PERSISTENT_DISPATCH_HOOKS_VERSION >= 3u)
int WafexExtCachePrepareBlockHook(
    void *opaque, uint64_t guest_pc, unsigned source_length,
    uint32_t decoded_count, uint32_t writable_hint) WAFEX_EXT_CACHE_NOEXCEPT;
int WafexExtCacheCompileSnapshotHook(
    void *opaque, uint64_t guest_pc, const unsigned char *guest_bytes,
    unsigned guest_length, unsigned *out_decoded_count,
    unsigned char *wasm_bytes, unsigned wasm_capacity, unsigned limit)
    WAFEX_EXT_CACHE_NOEXCEPT;
uint64_t WafexExtCacheTakeEvictionsHook(void *opaque) WAFEX_EXT_CACHE_NOEXCEPT;
#endif

#undef WAFEX_EXT_CACHE_NOEXCEPT

#ifdef __cplusplus
}
#endif
