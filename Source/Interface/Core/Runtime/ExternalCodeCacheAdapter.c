// SPDX-License-Identifier: MIT
#include "ExternalCodeCacheAdapter.h"

#include <stddef.h>

#if defined(__cplusplus)
#define WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT noexcept
#else
#define WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT
#endif

static void adapter_zero(void *memory, size_t size) {
  unsigned char *bytes = (unsigned char *)memory;
  size_t i = 0u;
  for (; i < size; ++i) {
    bytes[i] = 0u;
  }
}

static void clear_install_outputs(uint64_t *out_handle, uint64_t *out_slot,
                                  WafexSnapshotBlock *out_function,
                                  unsigned *out_count,
                                  unsigned *out_persistent) {
  if (out_handle != 0) *out_handle = 0u;
  if (out_slot != 0) *out_slot = 0u;
  if (out_function != 0) *out_function = 0;
  if (out_count != 0) *out_count = 0u;
  if (out_persistent != 0) *out_persistent = 0u;
}

static int valid_slot(uint64_t slot) {
  return slot != 0u && slot <= 0xffffffffull;
}

static void publish_inline_epoch_flags(
    const struct WafexExternalCodeCacheAdapter *adapter) {
  uint64_t word;
  if (adapter == 0 || adapter->cache == 0 ||
      adapter->inline_epoch_flags == 0) {
    return;
  }
  word = (adapter->cache->epoch << 1) |
         (adapter->cache->need_data_cache_flush != 0u ? 1ull : 0ull);
  __atomic_store_n(adapter->inline_epoch_flags, word, __ATOMIC_RELEASE);
}

static void bump_tail_epoch(void *opaque) {
  struct WafexExternalCodeCacheAdapter *adapter =
      (struct WafexExternalCodeCacheAdapter *)opaque;
  if (adapter != 0 && adapter->z1.bump_tail_cache_epoch != 0) {
    adapter->z1.bump_tail_cache_epoch(adapter->z1.user_data);
  }
  publish_inline_epoch_flags(adapter);
}

static int poll_invalidation(
    void *opaque, struct WafexExtCacheInvEvent *out_events,
    uint32_t max_events, uint32_t *out_count, uint32_t *out_overflowed,
    uint64_t *out_as_id, uint64_t *out_global_code_gen) {
  struct WafexExternalCodeCacheAdapter *adapter =
      (struct WafexExternalCodeCacheAdapter *)opaque;
  int overflowed = 0;
  uint32_t need_data_cache_flush = 0u;
  int status;
  if (out_count != 0) *out_count = 0u;
  if (out_overflowed != 0) *out_overflowed = 0u;
  if (adapter == 0 || adapter->z1.poll_invalidation == 0 ||
      out_count == 0 || out_overflowed == 0 || out_as_id == 0 ||
      out_global_code_gen == 0 || (out_events == 0 && max_events != 0u)) {
    return -1;
  }
  status = adapter->z1.poll_invalidation(
      adapter->z1.poll_user_data != 0 ? adapter->z1.poll_user_data
                                      : adapter->z1.user_data,
      out_events, max_events, out_count, &overflowed,
      out_as_id, out_global_code_gen, &need_data_cache_flush);
  if (status != 0) {
    return -1;
  }
  *out_overflowed = overflowed != 0 ? 1u : 0u;
  if (need_data_cache_flush != 0u) {
    adapter->cache->need_data_cache_flush = 1u;
    adapter->cache->force_single_step = 1u;
    publish_inline_epoch_flags(adapter);
  }
  return 0;
}

static int release_batch(void *opaque, const uint64_t *handles,
                         uint32_t count, uint32_t *out_released) {
  struct WafexExternalCodeCacheAdapter *adapter =
      (struct WafexExternalCodeCacheAdapter *)opaque;
  int status;
  if (out_released != 0) *out_released = 0u;
  if (adapter == 0 || adapter->z1.release_batch == 0 ||
      out_released == 0 || (handles == 0 && count != 0u)) {
    if (adapter != 0) adapter->last_release_batch_succeeded = 0u;
    return 0;
  }
  status = adapter->z1.release_batch(adapter->z1.user_data, handles, count,
                                     out_released);
  adapter->last_release_batch_succeeded =
      status == WAFEX_EXT_CACHE_ADAPTER_Z1_SLOT_OK;
  return adapter->last_release_batch_succeeded != 0u;
}

static int release_all(void *opaque) {
  struct WafexExternalCodeCacheAdapter *adapter =
      (struct WafexExternalCodeCacheAdapter *)opaque;
  if (adapter == 0 || adapter->z1.release_all == 0) {
    return 0;
  }
  return adapter->z1.release_all(adapter->z1.user_data) ==
         WAFEX_EXT_CACHE_ADAPTER_Z1_SLOT_OK;
}

static void flush_data_cache(void *opaque) {
  struct WafexExternalCodeCacheAdapter *adapter =
      (struct WafexExternalCodeCacheAdapter *)opaque;
  if (adapter != 0 && adapter->z1.flush_data_cache != 0) {
    adapter->z1.flush_data_cache(adapter->z1.user_data);
  }
}

static int install_module(void *opaque, const uint8_t *bytes, uint32_t length,
                          uint64_t *out_handle, uint64_t *out_slot,
                          WafexSnapshotBlock *out_function) {
  struct WafexExternalCodeCacheAdapter *adapter =
      (struct WafexExternalCodeCacheAdapter *)opaque;
  uint32_t retry = 0u;
  clear_install_outputs(out_handle, out_slot, out_function, 0, 0);
  if (adapter == 0 || bytes == 0 || length == 0u || out_handle == 0 ||
      out_slot == 0 || out_function == 0 ||
      adapter->z1.install_module == 0) {
    return 0;
  }

  for (;;) {
    int status;
    clear_install_outputs(out_handle, out_slot, out_function, 0, 0);
    status = adapter->z1.install_module(
        adapter->z1.user_data, bytes, (uint64_t)length, out_handle,
        out_function, out_slot);
    if (status == WAFEX_EXT_CACHE_ADAPTER_Z1_SLOT_OK) {
      if (*out_handle != 0u && *out_function != 0 && valid_slot(*out_slot)) {
        return 1;
      }
      if (*out_handle != 0u) {
        uint32_t released = 0u;
        bump_tail_epoch(adapter);
        (void)release_batch(adapter, out_handle, 1u, &released);
      }
      clear_install_outputs(out_handle, out_slot, out_function, 0, 0);
      return 0;
    }

    if (*out_handle != 0u) {
      uint32_t released = 0u;
      bump_tail_epoch(adapter);
      (void)release_batch(adapter, out_handle, 1u, &released);
    }
    clear_install_outputs(out_handle, out_slot, out_function, 0, 0);
    if (status != WAFEX_EXT_CACHE_ADAPTER_Z1_SLOT_FULL ||
        adapter->cache == 0 || retry >= WAFEX_EXT_CACHE_CAP) {
      return 0;
    }

    // Z1 deliberately owns no replacement policy. On SLOT_FULL, ask H1's
    // existing clock cache to retire one live entry, then retry the exact
    // already-compiled Wasm module. Tail epoch and batch release happen in
    // the cache before this callback attempts another installation.
    adapter->last_release_batch_succeeded = 1u;
    if (!WafexExtCacheEvictOne(adapter->cache) ||
        adapter->last_release_batch_succeeded == 0u) {
      return 0;
    }
    ++adapter->z1_full_retries;
    ++retry;
  }
}

static int resolve_slot(void *opaque, uint64_t handle,
                        uint64_t known_table_slot, uint64_t *out_slot,
                        WafexSnapshotBlock *out_function) {
  struct WafexExternalCodeCacheAdapter *adapter =
      (struct WafexExternalCodeCacheAdapter *)opaque;
  int status;
  if (out_slot != 0) *out_slot = 0u;
  if (out_function != 0) *out_function = 0;
  if (adapter == 0 || adapter->cache == 0 ||
      adapter->z1.resolve_handle == 0 || handle == 0u || out_slot == 0 ||
      out_function == 0) {
    return 0;
  }
  // Preserve the exact table slot captured at install time while validating
  // the generation-safe handle. Never convert a function pointer to an index.
  if (!valid_slot(known_table_slot)) return 0;
  status = adapter->z1.resolve_handle(adapter->z1.user_data, handle,
                                      out_function);
  if (status != WAFEX_EXT_CACHE_ADAPTER_Z1_SLOT_OK || *out_function == 0) {
    *out_function = 0;
    return 0;
  }
  // Z1's resolve ABI returns only the live callable value. The slot index
  // came from the matching successful install and is already stored in the
  // cache entry, so carry it forward without converting a function pointer.
  *out_slot = known_table_slot;
  return 1;
}

static uint32_t expected_page_count(uint64_t guest_pc, unsigned length) {
  uint64_t offset;
  uint64_t last;
  if (length == 0u) return 0u;
  offset = guest_pc & 4095ull;
  last = offset + (uint64_t)length - 1u;
  return (uint32_t)(last / 4096ull + 1ull);
}

#define WAFEX_EXT_CACHE_ADAPTER_PAGE_SIZE 4096ull
#define WAFEX_EXT_CACHE_ADAPTER_PAGE1_DELTA_OFFSET 117u
#define WAFEX_EXT_CACHE_ADAPTER_PAGE1_DELTA_MAX 0x7fffffll
#define WAFEX_EXT_CACHE_ADAPTER_PAGE1_DELTA_MIN (-0x7fffffll)

#if defined(__cplusplus)
static_assert(offsetof(struct WafexExtCacheEntry, bound_to_asid) == 115u,
              "WafexExtCacheEntry bound_to_asid offset changed");
static_assert(sizeof(struct WafexExtCacheEntry) == 120u,
              "WafexExtCacheEntry size changed");
#else
_Static_assert(offsetof(struct WafexExtCacheEntry, bound_to_asid) == 115u,
               "WafexExtCacheEntry bound_to_asid offset changed");
_Static_assert(sizeof(struct WafexExtCacheEntry) == 120u,
               "WafexExtCacheEntry size changed");
#endif

static int adapter_page1_delta_valid(uint64_t p0, uint64_t p1) {
  if ((p0 & (WAFEX_EXT_CACHE_ADAPTER_PAGE_SIZE - 1ull)) != 0u ||
      (p1 & (WAFEX_EXT_CACHE_ADAPTER_PAGE_SIZE - 1ull)) != 0u || p0 == p1) {
    return 0;
  }
  if (p1 > p0) {
    return ((p1 - p0) / WAFEX_EXT_CACHE_ADAPTER_PAGE_SIZE) <=
           (uint64_t)WAFEX_EXT_CACHE_ADAPTER_PAGE1_DELTA_MAX;
  }
  return ((p0 - p1) / WAFEX_EXT_CACHE_ADAPTER_PAGE_SIZE) <=
         (uint64_t)(-WAFEX_EXT_CACHE_ADAPTER_PAGE1_DELTA_MIN);
}

static int mtrack_page_equal(const WafexExternalMMPageDescV1 *a,
                             const WafexExternalMMPageDescV1 *b) {
  return a->asid == b->asid && a->va_page == b->va_page &&
         a->phys_pfn == b->phys_pfn && a->mapping_gen == b->mapping_gen &&
         a->content_gen == b->content_gen && a->flags == b->flags &&
         a->reserved == b->reserved;
}

static int mtrack_metadata_valid(
    const WafexExternalMMBlockMetadataV1 *metadata, uint64_t guest_pc,
    unsigned source_length, uint32_t writable_hint, uint32_t *out_guarded) {
  uint32_t expected;
  uint32_t has_guard = 0u;
  if (out_guarded) *out_guarded = 0u;
  if (metadata == 0 || metadata->struct_size < sizeof(*metadata) ||
      metadata->abi_version != WAFEX_EXTERNALMM_MTRACK_ABI_V1 ||
      metadata->reserved != 0u ||
      metadata->page_count == 0u ||
      metadata->page_count > WAFEX_MTRACK_MAX_PAGES || source_length == 0u) {
    return 0;
  }
  expected = expected_page_count(guest_pc, source_length);
  if (expected == 0u || expected > WAFEX_MTRACK_MAX_PAGES ||
      metadata->page_count != expected) {
    return 0;
  }
  for (uint32_t i = 0u; i < metadata->page_count; ++i) {
    const WafexExternalMMPageDescV1 *page = &metadata->pages[i];
    const uint32_t known = WAFEX_MTRACK_PAGE_CODE_GUARD |
                           WAFEX_MTRACK_PAGE_WRITE_PENDING;
    const uint64_t va0 =
        guest_pc & ~(uint64_t)(WAFEX_EXT_CACHE_ADAPTER_PAGE_SIZE - 1u);
    const uint64_t page_delta =
        (uint64_t)i * WAFEX_EXT_CACHE_ADAPTER_PAGE_SIZE;
    if (va0 > UINT64_MAX - page_delta) return 0;
    const uint64_t expected_va = va0 + page_delta;
    if (page->asid != metadata->asid || page->va_page != expected_va ||
        (page->va_page & (WAFEX_EXT_CACHE_ADAPTER_PAGE_SIZE - 1u)) != 0u ||
        page->phys_pfn == 0u || page->phys_pfn == UINT64_MAX ||
        page->reserved != 0u ||
        (page->flags & ~known) != 0u ||
        (page->flags & WAFEX_MTRACK_PAGE_WRITE_PENDING) != 0u) {
      return 0;
    }
    if ((page->flags & WAFEX_MTRACK_PAGE_CODE_GUARD) != 0u) has_guard = 1u;
    if ((metadata->effective_writable != 0u || writable_hint != 0u) &&
        (page->flags & WAFEX_MTRACK_PAGE_CODE_GUARD) == 0u) {
      return 0;
    }
  }
  if (out_guarded) *out_guarded = has_guard;
  return 1;
}

static int mtrack_metadata_matches_prefetch(
    const struct WafexExternalCodeCacheAdapter *adapter, uint64_t guest_pc,
    const WafexExternalMMBlockMetadataV1 *metadata) {
  if (!adapter || !metadata || adapter->mtrack_prefetch_valid == 0u ||
      adapter->mtrack_prefetch_pc != guest_pc ||
      metadata->asid != adapter->mtrack_prefetch_asid ||
      metadata->mode != adapter->mtrack_prefetch_mode ||
      metadata->global_code_gen != adapter->mtrack_prefetch_global_code_gen ||
      metadata->page_count > adapter->mtrack_prefetch_page_count) {
    return 0;
  }
  for (uint32_t i = 0u; i < metadata->page_count; ++i) {
    if (!mtrack_page_equal(&metadata->pages[i],
                           &adapter->mtrack_prefetch_pages[i])) {
      return 0;
    }
  }
  return 1;
}

static void mtrack_retire_prefetch(
    struct WafexExternalCodeCacheAdapter *adapter) {
  if (adapter == 0 || adapter->cache == 0 ||
      adapter->mtrack_prefetch_valid == 0u) {
    return;
  }
  for (uint32_t i = 0u; i < adapter->mtrack_prefetch_page_count &&
                       i < WAFEX_MTRACK_MAX_PAGES; ++i) {
    const uint64_t pfn = adapter->mtrack_prefetch_pages[i].phys_pfn;
    if (pfn != 0u && pfn != UINT64_MAX)
      (void)WafexExtCacheInvalidatePhysRangeReasonV1(
          adapter->cache, pfn, pfn + 1u,
          WAFEX_MTRACK_INVALIDATION_GUARDED_WRITE);
  }
  adapter->cache->prepared.valid = 0u;
  adapter->mtrack_stale = 1u;
}

#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
// Matches C3 W129 signed 24-bit page1_delta in trailing padding [117..119]
// of WafexExtCacheEntry (0 falls back to contiguous +1 page).
static uint64_t adapter_entry_page_base(
    const struct WafexExtCacheEntry *entry, uint32_t page) {
  const uint64_t p0 =
      entry->guest_pc & ~(WAFEX_EXT_CACHE_ADAPTER_PAGE_SIZE - 1ull);
  if (page == 0u) {
    return p0;
  }
  if (page == 1u) {
    const unsigned char *b = ((const unsigned char *)entry) +
                             WAFEX_EXT_CACHE_ADAPTER_PAGE1_DELTA_OFFSET;
    uint32_t u =
        (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16);
    if ((u & 0x800000u) != 0u) {
      u |= 0xff000000u;
    }
    int32_t delta = (int32_t)u;
    if (delta == 0) {
      delta = 1;
    }
    if (delta >= 0) {
      return p0 + (uint64_t)delta * WAFEX_EXT_CACHE_ADAPTER_PAGE_SIZE;
    }
    return p0 - (uint64_t)(-(int64_t)delta) *
                    WAFEX_EXT_CACHE_ADAPTER_PAGE_SIZE;
  }
  return p0 + (uint64_t)page * WAFEX_EXT_CACHE_ADAPTER_PAGE_SIZE;
}
#endif

int WafexExternalCodeCacheAdapterPrepareBlock(
    struct WafexExternalCodeCacheAdapter *adapter, uint64_t guest_pc,
    unsigned source_length, uint32_t decoded_count,
    uint32_t writable_hint) WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  struct WafexExternalCodeCacheBlockMetadata metadata;
  uint32_t expected;
  uint32_t i;
  uint32_t effective_writable;
  uint32_t preserved_source_len = 0u;
  uint32_t preserved_source_valid = 0u;
  uint64_t preserved_source_hash_lo = 0u;
  uint64_t preserved_source_hash_hi = 0u;
  const unsigned char *preserved_source_ptr = 0;
  uint64_t preserved_source_inv_serial = 0u;
  uint8_t preserved_source_from_lookup = 0u;
  uint16_t preserved_proven_hash_len = 0u;
  if (adapter == 0 || adapter->cache == 0 || adapter->describe_block == 0 ||
      source_length == 0u) {
    return 0;
  }
  if (adapter->mtrack_enabled != 0u) {
    if (adapter->describe_block_v1 != 0 &&
        WafexExternalCodeCacheAdapterPrepareBlockV1(
            adapter, guest_pc, source_length, decoded_count, writable_hint)) {
      adapter->lookup_prepared = decoded_count == 0u && source_length == 1u;
      return 1;
    }
    // A legacy descriptor can carry no MTrack proof. It is usable only when
    // the dispatcher has already selected the writable, one-instruction
    // transient path; a read-only hint must never fall back to persistence.
    if (writable_hint == 0u) return 0;
  }
  adapter_zero(&metadata, sizeof(metadata));
  if (!adapter->describe_block(adapter->describe_user_data, guest_pc,
                               source_length, &metadata)) {
    ++adapter->metadata_failures;
    return 0;
  }
  expected = expected_page_count(guest_pc, source_length);
  if (metadata.as_id == 0u || expected == 0u ||
      expected > WAFEX_EXT_CACHE_MAX_PAGES ||
      metadata.page_count < expected ||
      metadata.page_count > WAFEX_EXT_CACHE_MAX_PAGES) {
    ++adapter->metadata_failures;
    return 0;
  }
  effective_writable = metadata.effective_writable != 0u || writable_hint != 0u;
  {
    const uint64_t p0 = guest_pc & ~(WAFEX_EXT_CACHE_ADAPTER_PAGE_SIZE - 1ull);
    for (i = 0u; i < metadata.page_count; ++i) {
      if ((metadata.pages[i].guest_page_base &
           (WAFEX_EXT_CACHE_ADAPTER_PAGE_SIZE - 1ull)) != 0u) {
        ++adapter->metadata_failures;
        return 0;
      }
      if (i == 0u) {
        if (metadata.pages[0].guest_page_base != p0) {
          ++adapter->metadata_failures;
          return 0;
        }
      } else if (i < expected) {
        uint64_t expected_base =
            p0 + (uint64_t)i * WAFEX_EXT_CACHE_ADAPTER_PAGE_SIZE;
        if (metadata.pages[i].guest_page_base != expected_base) {
          ++adapter->metadata_failures;
          return 0;
        }
      } else if (i == 1u) {
        // Explicit 2nd branch/leaf page: allow coherent identical-page dedup
        // or any non-contiguous page base within signed 24-bit (+/-32 GiB).
        if (metadata.pages[1].guest_page_base == p0) {
          if (metadata.pages[1].phys_pfn != metadata.pages[0].phys_pfn ||
              metadata.pages[1].page_generation !=
                  metadata.pages[0].page_generation) {
            ++adapter->metadata_failures;
            return 0;
          }
        } else if (!adapter_page1_delta_valid(
                       p0, metadata.pages[1].guest_page_base)) {
          ++adapter->metadata_failures;
          return 0;
        }
      } else {
        uint64_t expected_base =
            p0 + (uint64_t)i * WAFEX_EXT_CACHE_ADAPTER_PAGE_SIZE;
        if (metadata.pages[i].guest_page_base != expected_base) {
          ++adapter->metadata_failures;
          return 0;
        }
      }
      if (metadata.pages[i].writable != 0u) effective_writable = 1u;
    }
  }
  if (adapter->force_transient_once != 0u) effective_writable = 1u;
  if (adapter->cache->prepared.valid != 0u &&
      adapter->cache->prepared.as_id == metadata.as_id &&
      adapter->cache->prepared.mode == metadata.mode &&
      adapter->cache->prepared.guest_pc == guest_pc &&
      adapter->cache->prepared.source_hash_valid != 0u &&
      adapter->cache->prepared.source_len == source_length) {
    preserved_source_len = adapter->cache->prepared.source_len;
    preserved_source_valid = 1u;
    preserved_source_hash_lo = adapter->cache->prepared.source_hash_lo;
    preserved_source_hash_hi = adapter->cache->prepared.source_hash_hi;
    preserved_source_ptr = adapter->cache->prepared.source_ptr;
    preserved_source_inv_serial = adapter->cache->prepared.source_invalidation_serial;
    preserved_source_from_lookup = adapter->cache->prepared.source_hash_from_lookup;
    preserved_proven_hash_len = adapter->cache->prepared.proven_hash_len;
  }
  if (!WafexExtCachePrepareBlock(
          adapter->cache, metadata.as_id, metadata.mode, guest_pc,
          metadata.global_code_gen, metadata.pages, metadata.page_count,
          decoded_count, effective_writable,
          metadata.need_data_cache_flush)) {
    ++adapter->metadata_failures;
    return 0;
  }
  if (preserved_source_valid != 0u) {
    adapter->cache->prepared.source_len = preserved_source_len;
    adapter->cache->prepared.source_hash_valid = preserved_source_valid;
    adapter->cache->prepared.source_hash_lo = preserved_source_hash_lo;
    adapter->cache->prepared.source_hash_hi = preserved_source_hash_hi;
    adapter->cache->prepared.source_ptr = preserved_source_ptr;
    adapter->cache->prepared.source_invalidation_serial = preserved_source_inv_serial;
    adapter->cache->prepared.source_hash_from_lookup = preserved_source_from_lookup;
    adapter->cache->prepared.proven_hash_len = preserved_proven_hash_len;
  }
  adapter->lookup_prepared = decoded_count == 0u && source_length == 1u;
  return 1;
}

static int remember_transient(struct WafexExternalCodeCacheAdapter *adapter,
                              uint64_t handle, uint64_t table_slot) {
  uint32_t i;
  uint32_t free_index = WAFEX_EXT_CACHE_ADAPTER_TRANSIENT_CAP;
  for (i = 0u; i < WAFEX_EXT_CACHE_ADAPTER_TRANSIENT_CAP; ++i) {
    if (adapter->transient[i].valid != 0u &&
        adapter->transient[i].handle == handle) {
      return 0;
    }
    if (adapter->transient[i].valid == 0u &&
        free_index == WAFEX_EXT_CACHE_ADAPTER_TRANSIENT_CAP) {
      free_index = i;
    }
  }
  if (free_index == WAFEX_EXT_CACHE_ADAPTER_TRANSIENT_CAP) return 0;
  adapter->transient[free_index].handle = handle;
  adapter->transient[free_index].table_slot = table_slot;
  adapter->transient[free_index].valid = 1u;
  ++adapter->active_transient;
  return 1;
}

static int forget_transient(struct WafexExternalCodeCacheAdapter *adapter,
                            uint64_t handle, uint64_t table_slot) {
  uint32_t i;
  for (i = 0u; i < WAFEX_EXT_CACHE_ADAPTER_TRANSIENT_CAP; ++i) {
    struct WafexExternalCodeCacheTransient *entry = &adapter->transient[i];
    if (entry->valid != 0u && entry->handle == handle &&
        entry->table_slot == table_slot) {
      entry->valid = 0u;
      entry->handle = 0u;
      entry->table_slot = 0u;
      if (adapter->active_transient != 0u) --adapter->active_transient;
      return 1;
    }
  }
  return 0;
}

#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
static int adapter_bind_direct_chaining(void *opaque, void *frame,
                                        uint64_t epoch) {
  struct WafexExternalCodeCacheAdapter *adapter =
      (struct WafexExternalCodeCacheAdapter *)opaque;
  if (adapter == 0 || adapter->cache == 0 || frame == 0 ||
      adapter->enable_direct_chaining == 0u ||
      adapter->cache->chain_enabled == 0u) {
    return 0;
  }
  adapter->bound_dispatch_frame = frame;
  adapter->bound_dispatch_epoch = epoch;
  return 1;
}

static void adapter_cache_direct_target(
    void *opaque, uint64_t guest_pc, uint64_t handle, uint64_t table_slot,
    uint64_t epoch_before, uint64_t epoch_after) {
  struct WafexExternalCodeCacheAdapter *adapter =
      (struct WafexExternalCodeCacheAdapter *)opaque;
  (void)guest_pc;
  (void)handle;
  (void)table_slot;
  if (adapter == 0 || adapter->cache == 0 || epoch_before != epoch_after ||
      adapter->enable_direct_chaining == 0u ||
      adapter->cache->chain_enabled == 0u) {
    return;
  }
  // The dispatcher-owned WasmTailCache is filled by its tail-target resolver.
  // This callback records the epoch observed by the bound external frame;
  // concrete edge slots are registered only by ResolveTailTarget, which has
  // the source exit and writable slot address needed for synchronous unlink.
  adapter->bound_dispatch_epoch = epoch_after;
}
#endif

int WafexExternalCodeCacheAdapterInit(
    struct WafexExternalCodeCacheAdapter *adapter,
    struct WafexExtCache *cache,
    WafexExternalCodeCacheCompileSnapshotFn compile_snapshot,
    void *compile_user_data,
    WafexExternalCodeCacheDescribeBlockFn describe_block,
    void *describe_user_data,
    const struct WafexExternalCodeCacheZ1Bindings *z1)
    WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  struct WafexExtCacheGlue glue;
  if (adapter == 0 || cache == 0 || compile_snapshot == 0 ||
      describe_block == 0 || z1 == 0 || z1->poll_invalidation == 0 ||
      z1->install_module == 0 || z1->resolve_handle == 0 ||
      z1->release_batch == 0 || z1->release_all == 0 ||
      z1->flush_data_cache == 0 || z1->bump_tail_cache_epoch == 0) {
    return 0;
  }
  adapter_zero(adapter, sizeof(*adapter));
  adapter->cache = cache;
  adapter->compile_snapshot = compile_snapshot;
  adapter->compile_user_data = compile_user_data;
  adapter->describe_block = describe_block;
  adapter->describe_user_data = describe_user_data;
  adapter->z1 = *z1;
  adapter->last_release_batch_succeeded = 1u;

  adapter_zero(&glue, sizeof(glue));
  glue.user_data = adapter;
  glue.poll_invalidation = poll_invalidation;
  glue.install_module = install_module;
  glue.resolve_slot = resolve_slot;
  glue.release_batch = release_batch;
  glue.release_all = release_all;
  glue.flush_data_cache = flush_data_cache;
  glue.bump_tail_epoch = bump_tail_epoch;
  WafexExtCacheInit(cache, &glue);
  WafexExtCacheSetEnabled(cache, 0u);
  return 1;
}

int WafexExternalCodeCacheAdapterSetPersistentReuse(
    struct WafexExternalCodeCacheAdapter *adapter, uint32_t enabled)
    WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  if (adapter == 0 || adapter->cache == 0) return 0;
  adapter->persistent_reuse_enabled = enabled != 0u;
  WafexExtCacheSetEnabled(adapter->cache,
                          adapter->persistent_reuse_enabled);
  return 1;
}

int WafexExternalCodeCacheAdapterSetDeferCompileSourceHash(
    struct WafexExternalCodeCacheAdapter *adapter, uint32_t enabled)
    WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  if (adapter == 0 || adapter->cache == 0) return 0;
  adapter->defer_compile_source_hash = enabled != 0u ? 1u : 0u;
  return 1;
}

int WafexExternalCodeCacheAdapterSetMTrackV1(
    struct WafexExternalCodeCacheAdapter *adapter, uint32_t enabled,
    WafexExternalCodeCacheDescribeBlockV1Fn describe_block,
    void *describe_user_data,
    WafexExternalCodeCacheMarkCodePagesAndCheckGenV1Fn mark_code_pages,
    void *mark_code_pages_user_data)
    WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  if (adapter == 0 || adapter->cache == 0) return 0;
  enabled = enabled != 0u ? 1u : 0u;
  if (enabled != 0u && (describe_block == 0 || mark_code_pages == 0)) return 0;
  adapter->mtrack_enabled = enabled;
  if (enabled == 0u) adapter->mtrack_stage2_enabled = 0u;
  adapter->describe_block_v1 = describe_block;
  adapter->describe_block_v1_user_data = describe_user_data;
  adapter->mark_code_pages_and_check_gen_v1 = mark_code_pages;
  adapter->mark_code_pages_user_data = mark_code_pages_user_data;
  adapter->mtrack_prefetch_valid = 0u;
  adapter->mtrack_prefetch_guarded = 0u;
  adapter->mtrack_stale = 0u;
  adapter_zero(&adapter->mtrack_prefetch_metadata,
               sizeof(adapter->mtrack_prefetch_metadata));
  WafexExtCacheSetMTrackEnabled(adapter->cache, enabled);
  return 1;
}

int WafexExternalCodeCacheAdapterSetMTrackStage2(
    struct WafexExternalCodeCacheAdapter *adapter, uint32_t enabled)
    WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  if (adapter == 0 || adapter->cache == 0 || enabled > 1u ||
      (enabled != 0u && adapter->mtrack_enabled == 0u)) {
    return 0;
  }
  if (adapter->mtrack_stage2_enabled != 0u && enabled == 0u &&
      !WafexExternalCodeCacheAdapterReleaseAll(adapter)) {
    return 0;
  }
  adapter->mtrack_stage2_enabled = enabled;
  adapter->mtrack_prefetch_valid = 0u;
  adapter->mtrack_prefetch_guarded = 0u;
  adapter->mtrack_stale = 0u;
  return 1;
}

int WafexExternalCodeCacheAdapterPrepareBlockV1(
    struct WafexExternalCodeCacheAdapter *adapter, uint64_t guest_pc,
    unsigned source_length, uint32_t decoded_count, uint32_t writable_hint)
    WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  WafexExternalMMBlockMetadataV1 metadata;
  uint32_t guarded = 0u;
  uint32_t source_len = 0u;
  uint32_t source_valid = 0u;
  uint64_t hash_lo = 0u, hash_hi = 0u;
  const unsigned char *source_ptr = 0;
  uint64_t source_serial = 0u;
  uint8_t source_from_lookup = 0u;
  uint16_t proven_hash_len = 0u;
  if (adapter == 0 || adapter->cache == 0 ||
      adapter->mtrack_enabled == 0u || adapter->describe_block_v1 == 0 ||
      source_length == 0u) {
    return 0;
  }
  adapter->lookup_prepared = 0u;
  if (source_length == 1u && decoded_count == 0u &&
      adapter->mtrack_prefetch_valid != 0u &&
      adapter->mtrack_prefetch_pc == guest_pc) {
    // The initial cache lookup must validate every page that could hold the
    // instruction bytes. The 15-byte prefetch descriptor already covers both
    // pages at a boundary, so a one-byte lookup may not collapse it to page 0.
    metadata = adapter->mtrack_prefetch_metadata;
    guarded = adapter->mtrack_prefetch_guarded;
  } else {
    adapter_zero(&metadata, sizeof(metadata));
    metadata.struct_size = sizeof(metadata);
    metadata.abi_version = WAFEX_EXTERNALMM_MTRACK_ABI_V1;
    if (!adapter->describe_block_v1(adapter->describe_block_v1_user_data,
                                    guest_pc, source_length, &metadata) ||
        !mtrack_metadata_valid(&metadata, guest_pc, source_length,
                               writable_hint, &guarded)) {
      ++adapter->metadata_failures;
      mtrack_retire_prefetch(adapter);
      return 0;
    }
  }
  if (adapter->mtrack_prefetch_valid != 0u &&
      adapter->mtrack_prefetch_pc == guest_pc &&
      !mtrack_metadata_matches_prefetch(adapter, guest_pc, &metadata)) {
    mtrack_retire_prefetch(adapter);
    ++adapter->cache->stats.mtrack_generation_rejects;
    return 0;
  }
  if (adapter->cache->prepared.valid != 0u &&
      adapter->cache->prepared.as_id == metadata.asid &&
      adapter->cache->prepared.mode == metadata.mode &&
      adapter->cache->prepared.guest_pc == guest_pc &&
      adapter->cache->prepared.source_hash_valid != 0u &&
      adapter->cache->prepared.source_len == source_length) {
    source_len = adapter->cache->prepared.source_len;
    source_valid = 1u;
    hash_lo = adapter->cache->prepared.source_hash_lo;
    hash_hi = adapter->cache->prepared.source_hash_hi;
    source_ptr = adapter->cache->prepared.source_ptr;
    source_serial = adapter->cache->prepared.source_invalidation_serial;
    source_from_lookup = adapter->cache->prepared.source_hash_from_lookup;
    proven_hash_len = adapter->cache->prepared.proven_hash_len;
  }
  // Do not weaken the legacy writable hint unless every writable backing page
  // carries the guard proof. The descriptor callback may also certify RX pages.
  if ((writable_hint != 0u || metadata.effective_writable != 0u) &&
      guarded == 0u) {
    mtrack_retire_prefetch(adapter);
    return 0;
  }
  metadata.effective_writable = 0u;
  if (metadata.need_data_cache_flush != 0u ||
      !adapter->mark_code_pages_and_check_gen_v1(
          adapter->mark_code_pages_user_data, metadata.asid,
          metadata.pages, metadata.page_count) ||
      !WafexExtCachePrepareBlockMTrackV1(adapter->cache, &metadata, guest_pc,
                                         decoded_count)) {
    ++adapter->metadata_failures;
    mtrack_retire_prefetch(adapter);
    return 0;
  }
  if (source_valid != 0u) {
    adapter->cache->prepared.source_len = source_len;
    adapter->cache->prepared.source_hash_valid = source_valid;
    adapter->cache->prepared.source_hash_lo = hash_lo;
    adapter->cache->prepared.source_hash_hi = hash_hi;
    adapter->cache->prepared.source_ptr = source_ptr;
    adapter->cache->prepared.source_invalidation_serial = source_serial;
    adapter->cache->prepared.source_hash_from_lookup = source_from_lookup;
    adapter->cache->prepared.proven_hash_len = proven_hash_len;
  }
  adapter->lookup_prepared = 1u;
  return 1;
}

int WafexExternalCodeCacheAdapterBeginMTrackV1(
    void *opaque, uint64_t guest_pc, unsigned maximum_instruction_bytes)
    WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  struct WafexExternalCodeCacheAdapter *adapter =
      (struct WafexExternalCodeCacheAdapter *)opaque;
  WafexExternalMMBlockMetadataV1 metadata;
  uint32_t guarded = 0u;
  if (adapter == 0 || adapter->mtrack_enabled == 0u ||
      adapter->describe_block_v1 == 0 ||
      adapter->mark_code_pages_and_check_gen_v1 == 0) {
    return WAFEX_MTRACK_DISPATCH_DISABLED;
  }
  adapter->mtrack_prefetch_valid = 0u;
  adapter->mtrack_prefetch_guarded = 0u;
  adapter->mtrack_stale = 0u;
  if (maximum_instruction_bytes == 0u ||
      maximum_instruction_bytes > WAFEX_SNAPSHOT_DISPATCH_MAX_GUEST_BYTES ||
      (adapter->mtrack_stage2_enabled == 0u &&
       maximum_instruction_bytes > 15u))
    return WAFEX_MTRACK_DISPATCH_TRANSIENT;
  adapter_zero(&metadata, sizeof(metadata));
  metadata.struct_size = sizeof(metadata);
  metadata.abi_version = WAFEX_EXTERNALMM_MTRACK_ABI_V1;
  if (!adapter->describe_block_v1(adapter->describe_block_v1_user_data,
                                  guest_pc, maximum_instruction_bytes,
                                  &metadata) ||
      !mtrack_metadata_valid(&metadata, guest_pc, maximum_instruction_bytes,
                             0u, &guarded)) {
    return WAFEX_MTRACK_DISPATCH_TRANSIENT;
  }
  if (metadata.effective_writable != 0u && guarded == 0u)
    return WAFEX_MTRACK_DISPATCH_TRANSIENT;
  if (!adapter->mark_code_pages_and_check_gen_v1(
          adapter->mark_code_pages_user_data, metadata.asid, metadata.pages,
          metadata.page_count)) {
    return WAFEX_MTRACK_DISPATCH_RETRY;
  }
  adapter->mtrack_prefetch_pc = guest_pc;
  adapter->mtrack_prefetch_len = maximum_instruction_bytes;
  adapter->mtrack_prefetch_page_count = metadata.page_count;
  adapter->mtrack_prefetch_asid = metadata.asid;
  adapter->mtrack_prefetch_mode = metadata.mode;
  adapter->mtrack_prefetch_global_code_gen = metadata.global_code_gen;
  adapter->mtrack_prefetch_metadata = metadata;
  for (uint32_t i = 0u; i < metadata.page_count; ++i)
    adapter->mtrack_prefetch_pages[i] = metadata.pages[i];
  adapter->mtrack_prefetch_guarded = 1u;
  adapter->mtrack_prefetch_valid = 1u;
  return WAFEX_MTRACK_DISPATCH_GUARDED;
}

int WafexExternalCodeCacheAdapterValidateMTrackV1(
    void *opaque, uint64_t guest_pc, uint32_t phase)
    WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  struct WafexExternalCodeCacheAdapter *adapter =
      (struct WafexExternalCodeCacheAdapter *)opaque;
  WafexExternalMMBlockMetadataV1 metadata;
  uint32_t guarded = 0u;
  if (adapter == 0 || adapter->mtrack_enabled == 0u ||
      adapter->mtrack_prefetch_valid == 0u ||
      adapter->mtrack_prefetch_guarded == 0u) {
    return WAFEX_MTRACK_DISPATCH_DISABLED;
  }
  if (guest_pc != adapter->mtrack_prefetch_pc ||
      (phase != WAFEX_MTRACK_VALIDATE_AFTER_FETCH &&
       phase != WAFEX_MTRACK_VALIDATE_AFTER_COMPILE &&
       phase != WAFEX_MTRACK_VALIDATE_BEFORE_ENTRY)) {
    return WAFEX_MTRACK_DISPATCH_ERROR;
  }
  adapter_zero(&metadata, sizeof(metadata));
  metadata.struct_size = sizeof(metadata);
  metadata.abi_version = WAFEX_EXTERNALMM_MTRACK_ABI_V1;
  if (!adapter->describe_block_v1(adapter->describe_block_v1_user_data,
                                  guest_pc, adapter->mtrack_prefetch_len,
                                  &metadata) ||
      !mtrack_metadata_valid(&metadata, guest_pc,
                             adapter->mtrack_prefetch_len, 0u, &guarded) ||
      (metadata.effective_writable != 0u && guarded == 0u) ||
      metadata.need_data_cache_flush != 0u || adapter->mtrack_stale != 0u ||
      !mtrack_metadata_matches_prefetch(adapter, guest_pc, &metadata)) {
    ++adapter->cache->stats.mtrack_generation_rejects;
    mtrack_retire_prefetch(adapter);
    return WAFEX_MTRACK_DISPATCH_RETRY;
  }
  if (!adapter->mark_code_pages_and_check_gen_v1(
          adapter->mark_code_pages_user_data, metadata.asid, metadata.pages,
          metadata.page_count)) {
    ++adapter->cache->stats.mtrack_generation_rejects;
    mtrack_retire_prefetch(adapter);
    return WAFEX_MTRACK_DISPATCH_RETRY;
  }
  return WAFEX_MTRACK_DISPATCH_GUARDED;
}

int WafexExternalCodeCacheAdapterPopulateMTrackHooks(
    struct WafexExternalCodeCacheAdapter *adapter,
    struct WafexSnapshotDispatchHooks *snapshot_hooks)
    WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  if (adapter == 0 || adapter->mtrack_enabled == 0u ||
      snapshot_hooks == 0 || adapter->describe_block_v1 == 0 ||
      adapter->mark_code_pages_and_check_gen_v1 == 0 ||
      snapshot_hooks->hooks_size < WAFEX_SNAPSHOT_DISPATCH_MTRACK_V1_SIZE) {
    return 0;
  }
  snapshot_hooks->mtrack_begin = WafexExternalCodeCacheAdapterBeginMTrackV1;
  snapshot_hooks->mtrack_validate =
      WafexExternalCodeCacheAdapterValidateMTrackV1;
  return 1;
}

#if WAFEX_PERSISTENT_DISPATCH_HOOKS_VERSION >= 3u
// C3 W28 (#2335): PopulateHooks overrides out_hooks->opaque = adapter, so
// take_evictions must unwrap adapter->cache instead of casting adapter directly
// to struct WafexExtCache *.
static uint64_t WafexExternalCodeCacheAdapterTakeEvictions(void *opaque)
    WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  struct WafexExternalCodeCacheAdapter *adapter =
      (struct WafexExternalCodeCacheAdapter *)opaque;
  if (adapter == 0 || adapter->cache == 0) return 0u;
  return WafexExtCacheTakeEvictionsHook(adapter->cache);
}
#endif

int WafexExternalCodeCacheAdapterPopulateHooks(
    struct WafexExternalCodeCacheAdapter *adapter,
    struct WafexPersistentDispatchHooks *out_hooks)
    WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  if (adapter == 0 || adapter->cache == 0 || out_hooks == 0 ||
      !WafexExtCachePopulateHooks(adapter->cache, out_hooks)) {
    return 0;
  }
  out_hooks->opaque = adapter;
  out_hooks->lookup_block = WafexExternalCodeCacheAdapterLookupBlock;
  out_hooks->install_block = WafexExternalCodeCacheAdapterInstallBlock;
  out_hooks->release_block = WafexExternalCodeCacheAdapterReleaseBlock;
  out_hooks->release_all = WafexExternalCodeCacheAdapterReleaseAll;
  out_hooks->sync_invalidation = WafexExternalCodeCacheAdapterSyncInvalidation;
  out_hooks->on_data_cache_flush =
      WafexExternalCodeCacheAdapterOnDataCacheFlush;
#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
  out_hooks->bind_direct_chaining = adapter_bind_direct_chaining;
  out_hooks->cache_direct_target = adapter_cache_direct_target;
#endif
#if WAFEX_PERSISTENT_DISPATCH_HOOKS_VERSION >= 3u
  out_hooks->prepare_block = WafexExternalCodeCacheAdapterPrepareBlockHook;
  out_hooks->compile_snapshot = WafexExternalCodeCacheAdapterCompileSnapshot;
  out_hooks->take_evictions = WafexExternalCodeCacheAdapterTakeEvictions;
#endif
  // This is the dispatcher's bitmask, not the adapter's boolean registry gate.
  // The dispatcher owner selects 0, 2, or 3 after hook population.
  out_hooks->enable_direct_chaining = 0u;
  return 1;
}

int WafexExternalCodeCacheAdapterLookupBlock(
    void *opaque, uint64_t guest_pc, unsigned limit, uint64_t *out_handle,
    uint64_t *out_table_slot, WafexSnapshotBlock *out_function,
    unsigned *out_count, unsigned *out_writable)
    WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  struct WafexExternalCodeCacheAdapter *adapter =
      (struct WafexExternalCodeCacheAdapter *)opaque;
  if (adapter == 0 || adapter->cache == 0 || limit == 0u ||
      out_handle == 0 || out_table_slot == 0 || out_function == 0 ||
      out_count == 0 || out_writable == 0 ||
      adapter->lookup_prepared == 0u ||
      adapter->cache->prepared.valid == 0u ||
      adapter->cache->prepared.guest_pc != guest_pc) {
    if (out_handle != 0) *out_handle = 0u;
    if (out_table_slot != 0) *out_table_slot = 0u;
    if (out_function != 0) *out_function = 0;
    if (out_count != 0) *out_count = 0u;
    if (out_writable != 0) *out_writable = 0u;
    return WafexPersistentBlockError;
  }
  adapter->lookup_prepared = 0u;
  return WafexExtCacheLookupBlock(adapter->cache, guest_pc, limit, out_handle,
                                  out_table_slot, out_function, out_count,
                                  out_writable);
}

int WafexExternalCodeCacheAdapterLookupBlockWithSnapshot(
    void *opaque, uint64_t guest_pc, const unsigned char *snapshot,
    unsigned snapshot_length, unsigned limit, uint64_t *out_handle,
    uint64_t *out_table_slot, WafexSnapshotBlock *out_function,
    unsigned *out_count, unsigned *out_writable)
    WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  struct WafexExternalCodeCacheAdapter *adapter =
      (struct WafexExternalCodeCacheAdapter *)opaque;
  /* WafexExtCacheLookupBlockWithSnapshot records the 128-bit source
   * fingerprint once immediately below; avoid hashing the same bytes twice. */
  if (adapter == 0 || adapter->cache == 0 || snapshot == 0 ||
      snapshot_length == 0u || limit == 0u ||
      !WafexExternalCodeCacheAdapterPrepareBlock(
          adapter, guest_pc, snapshot_length, 0u, 0u)) {
    if (out_handle != 0) *out_handle = 0u;
    if (out_table_slot != 0) *out_table_slot = 0u;
    if (out_function != 0) *out_function = 0;
    if (out_count != 0) *out_count = 0u;
    if (out_writable != 0) *out_writable = 0u;
    return WafexPersistentBlockError;
  }
  adapter->lookup_prepared = 0u;
  return WafexExtCacheLookupBlockWithSnapshot(
      adapter->cache, guest_pc, limit, snapshot, snapshot_length, out_handle,
      out_table_slot, out_function, out_count, out_writable);
}

int WafexExternalCodeCacheAdapterLookupBlockWithSnapshotHook(
    void *opaque, uint64_t guest_pc, const unsigned char *snapshot,
    unsigned snapshot_length, unsigned limit, uint64_t *out_handle,
    uint64_t *out_table_slot, WafexSnapshotBlock *out_function,
    unsigned *out_count, unsigned *out_writable)
    WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  return WafexExternalCodeCacheAdapterLookupBlockWithSnapshot(
      opaque, guest_pc, snapshot, snapshot_length, limit, out_handle,
      out_table_slot, out_function, out_count, out_writable);
}

int WafexExternalCodeCacheAdapterPrepareBlockHook(
    void *opaque, uint64_t guest_pc, unsigned source_length,
    uint32_t decoded_count, uint32_t writable_hint)
    WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  return WafexExternalCodeCacheAdapterPrepareBlock(
      (struct WafexExternalCodeCacheAdapter *)opaque, guest_pc, source_length,
      decoded_count, writable_hint);
}

int WafexExternalCodeCacheAdapterCompileSnapshot(
    void *opaque, uint64_t guest_pc, const unsigned char *x86_bytes,
    unsigned x86_length, unsigned *out_decoded, unsigned char *wasm_bytes,
    unsigned wasm_capacity, unsigned instruction_limit)
    WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  struct WafexExternalCodeCacheAdapter *adapter =
      (struct WafexExternalCodeCacheAdapter *)opaque;
  unsigned decoded = 0u;
  int wasm_length;
  if (out_decoded != 0) *out_decoded = 0u;
  if (adapter == 0 || adapter->compile_snapshot == 0 || x86_bytes == 0 ||
      x86_length == 0u || out_decoded == 0 || wasm_bytes == 0 ||
      wasm_capacity == 0u || instruction_limit == 0u) {
    return WAFEX_EXT_CACHE_ADAPTER_COMPILE_ERROR;
  }
  ++adapter->compile_calls;
  wasm_length = adapter->compile_snapshot(
      adapter->compile_user_data, guest_pc, x86_bytes, x86_length, &decoded,
      wasm_bytes, wasm_capacity, instruction_limit);
  if (wasm_length == WAFEX_EXT_CACHE_ADAPTER_COMPILE_NEED_PAGE) {
    ++adapter->need_page_returns;
    return WAFEX_EXT_CACHE_ADAPTER_COMPILE_NEED_PAGE;
  }
#if WAFEX_PERSISTENT_DISPATCH_HOOKS_VERSION >= 3u
  if (wasm_length == WafexSnapshotCompileNeedBranchPage) {
    if (decoded == 0u) {
      ++adapter->need_page_returns;
      return WafexSnapshotCompileNeedBranchPage;
    }
    ++adapter->compile_failures;
    return WAFEX_EXT_CACHE_ADAPTER_COMPILE_ERROR;
  }
#endif
  if (wasm_length <= 0 || (uint32_t)wasm_length > wasm_capacity ||
      decoded == 0u || decoded > instruction_limit) {
    ++adapter->compile_failures;
    return WAFEX_EXT_CACHE_ADAPTER_COMPILE_ERROR;
  }
  if (adapter->cache != 0 && adapter->defer_compile_source_hash == 0u) {
    struct WafexExtCache *cache = adapter->cache;
    if (cache->prepared.valid == 0u ||
        cache->prepared.guest_pc != guest_pc ||
        cache->prepared.source_hash_valid == 0u ||
        cache->prepared.source_hash_from_lookup == 0u ||
        cache->prepared.source_len != x86_length ||
        cache->prepared.source_ptr != x86_bytes ||
        cache->prepared.source_invalidation_serial != cache->invalidation_serial) {
      (void)WafexExtCacheRecordPreparedSource(cache, guest_pc, x86_bytes,
                                              x86_length);
    }
  }
  *out_decoded = decoded;
  return wasm_length;
}

int WafexExternalCodeCacheAdapterRecordConsumedSource(
    struct WafexExternalCodeCacheAdapter *adapter, uint64_t guest_pc,
    const unsigned char *x86_bytes, unsigned x86_length,
    unsigned consumed_bytes) WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  if (adapter == 0 || adapter->cache == 0) {
    return 0;
  }
  return WafexExtCacheRecordPreparedSourceExact(adapter->cache, guest_pc,
                                                x86_bytes, x86_length,
                                                consumed_bytes);
}

int WafexExternalCodeCacheAdapterRecordConsumedSource2Page(
    struct WafexExternalCodeCacheAdapter *adapter, uint64_t guest_pc,
    const unsigned char *page1_bytes, unsigned page1_length,
    unsigned consumed_bytes,
    const unsigned char *page2_bytes, unsigned page2_length)
    WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  if (adapter == 0 || adapter->cache == 0) {
    return 0;
  }
  return WafexExtCacheRecordPreparedSource2Page(adapter->cache, guest_pc,
                                                page1_bytes, page1_length,
                                                consumed_bytes,
                                                page2_bytes, page2_length);
}

int WafexExternalCodeCacheAdapterInstallBlock(
    void *opaque, uint64_t guest_pc, const unsigned char *bytes, unsigned len,
    unsigned limit, unsigned writable, uint64_t *out_handle,
    uint64_t *out_table_slot, WafexSnapshotBlock *out_function,
    unsigned *out_count, unsigned *out_persistent)
    WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  struct WafexExternalCodeCacheAdapter *adapter =
      (struct WafexExternalCodeCacheAdapter *)opaque;
  int installed;
  if (out_persistent != 0) *out_persistent = 0u;
  clear_install_outputs(out_handle, out_table_slot, out_function, out_count,
                        out_persistent);
  if (adapter == 0 || adapter->cache == 0 || bytes == 0 || len == 0u ||
      limit == 0u || out_handle == 0 || out_table_slot == 0 ||
      out_function == 0 || out_count == 0 || out_persistent == 0 ||
      adapter->cache->prepared.valid == 0u ||
      adapter->cache->prepared.guest_pc != guest_pc ||
      adapter->cache->prepared.block_count == 0u ||
      adapter->cache->prepared.block_count > limit) {
    return WafexPersistentBlockError;
  }

  if (adapter->mtrack_enabled != 0u && writable == 0u &&
      adapter->mtrack_prefetch_valid != 0u &&
      WafexExternalCodeCacheAdapterValidateMTrackV1(
          adapter, guest_pc, WAFEX_MTRACK_VALIDATE_AFTER_COMPILE) !=
          WAFEX_MTRACK_DISPATCH_GUARDED) {
    clear_install_outputs(out_handle, out_table_slot, out_function, out_count,
                          out_persistent);
    return WafexPersistentBlockError;
  }

  adapter->last_release_batch_succeeded = 1u;
  installed = WafexExtCacheInstallBlock(
      adapter->cache, guest_pc, bytes, len, limit, writable, out_handle, out_table_slot,
      out_function, out_count, out_persistent);
  if (installed != WafexPersistentBlockReady) {
    if (adapter->last_release_batch_succeeded == 0u) {
      (void)WafexExternalCodeCacheAdapterReleaseAll(adapter);
    }
    clear_install_outputs(out_handle, out_table_slot, out_function, out_count,
                          out_persistent);
    return installed;
  }
  if (adapter->last_release_batch_succeeded == 0u) {
    (void)WafexExternalCodeCacheAdapterReleaseAll(adapter);
    clear_install_outputs(out_handle, out_table_slot, out_function, out_count,
                          out_persistent);
    return WafexPersistentBlockError;
  }
  if (*out_persistent == 0u &&
      !remember_transient(adapter, *out_handle, *out_table_slot)) {
    WafexExtCacheReleaseBlock(adapter->cache, *out_handle, *out_table_slot);
    clear_install_outputs(out_handle, out_table_slot, out_function, out_count,
                          out_persistent);
    return WafexPersistentBlockError;
  }
  if (*out_persistent != 0u && adapter->force_transient_once != 0u) {
    // PrepareBlock makes this impossible; treat a violation as a cache error.
    (void)WafexExternalCodeCacheAdapterReleaseAll(adapter);
    clear_install_outputs(out_handle, out_table_slot, out_function, out_count,
                          out_persistent);
    return WafexPersistentBlockError;
  }
  adapter->force_transient_once = 0u;
  publish_inline_epoch_flags(adapter);
  return WafexPersistentBlockReady;
}

void WafexExternalCodeCacheAdapterReleaseBlock(void *opaque, uint64_t handle,
                                               uint64_t table_slot)
    WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  struct WafexExternalCodeCacheAdapter *adapter =
      (struct WafexExternalCodeCacheAdapter *)opaque;
  if (adapter == 0 || adapter->cache == 0 || handle == 0u ||
      !forget_transient(adapter, handle, table_slot)) {
    return;
  }
  WafexExtCacheReleaseBlock(adapter->cache, handle, table_slot);
  ++adapter->transient_releases;
  publish_inline_epoch_flags(adapter);
}

int WafexExternalCodeCacheAdapterSyncInvalidation(
    void *opaque, uint64_t *out_epoch, uint32_t *out_flags)
    WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  struct WafexExternalCodeCacheAdapter *adapter =
      (struct WafexExternalCodeCacheAdapter *)opaque;
  uint64_t invalidation_before;
  uint32_t flags = 0u;
  uint32_t i;
  if (adapter == 0 || adapter->cache == 0) return 0;
  invalidation_before = adapter->cache->invalidation_serial;
  if (!WafexExtCacheSyncInvalidation(adapter->cache, out_epoch, &flags)) {
    return 0;
  }
  if (out_flags != 0) *out_flags = flags;
  publish_inline_epoch_flags(adapter);
  if (adapter->cache->invalidation_serial == invalidation_before &&
      flags == 0u) return 1;
  // A transient writable/Order-B slot is scoped to the execution interval
  // before an invalidation. Drain it synchronously even though it is outside
  // the persistent cache's entry table.
  for (i = 0u; i < WAFEX_EXT_CACHE_ADAPTER_TRANSIENT_CAP; ++i) {
    struct WafexExternalCodeCacheTransient *entry = &adapter->transient[i];
    if (entry->valid != 0u) {
      const uint64_t handle = entry->handle;
      const uint64_t table_slot = entry->table_slot;
      uint32_t released = 0u;
      if (adapter->z1.release_batch == 0 ||
          adapter->z1.release_batch(adapter->z1.user_data, &handle, 1u,
                                    &released) !=
              WAFEX_EXT_CACHE_ADAPTER_Z1_SLOT_OK ||
          released != 1u) {
        return 0;
      }
      (void)forget_transient(adapter, handle, table_slot);
      ++adapter->transient_releases;
    }
  }
  return 1;
}

uint32_t WafexExtCacheAdapterInvalidatePhysRange(
    void *opaque, uint64_t phys_pfn_start,
    uint64_t phys_pfn_end) WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  return WafexExtCacheAdapterInvalidatePhysRangeReasonV1(
      opaque, phys_pfn_start, phys_pfn_end,
      WAFEX_MTRACK_INVALIDATION_UNKNOWN);
}

uint32_t WafexExtCacheAdapterInvalidatePhysRangeReasonV1(
    void *opaque, uint64_t phys_pfn_start, uint64_t phys_pfn_end,
    WafexExternalMMInvalidationReasonV1 reason)
    WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  struct WafexExternalCodeCacheAdapter *adapter =
      (struct WafexExternalCodeCacheAdapter *)opaque;
  uint32_t retired;
  if (adapter == 0 || adapter->cache == 0) return 0u;
  retired = WafexExtCacheInvalidatePhysRangeReasonV1(
      adapter->cache, phys_pfn_start, phys_pfn_end, reason);
  publish_inline_epoch_flags(adapter);
  return retired;
}

int WafexExternalCodeCacheAdapterSetMTrackInvalidationDiagnosticsV1(
    struct WafexExternalCodeCacheAdapter *adapter, uint32_t enabled)
    WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  return adapter != 0 && adapter->cache != 0
             ? WafexExtCacheSetMTrackInvalidationDiagnosticsV1(
                   adapter->cache, enabled)
             : 0;
}

int WafexExternalCodeCacheAdapterReadMTrackInvalidationStatsV1(
    const struct WafexExternalCodeCacheAdapter *adapter,
    WafexExternalMMInvalidationStatsV1 *out_stats)
    WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  return adapter != 0 && adapter->cache != 0
             ? WafexExtCacheReadMTrackInvalidationStatsV1(adapter->cache,
                                                         out_stats)
             : 0;
}

int WafexExternalCodeCacheAdapterSetInlineEpochFlags(
    struct WafexExternalCodeCacheAdapter *adapter,
    uint64_t *inline_epoch_flags) WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  if (adapter == 0 || adapter->cache == 0) return 0;
  adapter->inline_epoch_flags = inline_epoch_flags;
  publish_inline_epoch_flags(adapter);
  return 1;
}

int WafexExternalCodeCacheAdapterSetDirectChaining(
    struct WafexExternalCodeCacheAdapter *adapter, uint32_t enabled)
    WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  if (adapter == 0 || adapter->cache == 0) return 0;
  if (enabled > 1u) return 0;
  if (!WafexExtCacheChainSetEnabled(adapter->cache, enabled)) {
    adapter->enable_direct_chaining = 0u;
    return 0;
  }
  adapter->enable_direct_chaining = enabled;
  return 1;
}

#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
static uint32_t entry_source_length(const struct WafexExtCacheEntry *entry) {
  if (entry == 0 || entry->page_count == 0u ||
      entry->page_count > WAFEX_EXT_CACHE_MAX_PAGES ||
      entry->source_hash_valid == 0u || entry->source_len == 0u) {
    return 0u;
  }
  return entry->source_len;
}

static struct WafexExtCacheEntry *find_entry_by_handle_slot(
    struct WafexExtCache *cache, uint64_t handle, uint64_t table_slot) {
  uint32_t entry_index = 0u;
  if (WafexExtCacheChainFindEntry(cache, handle, table_slot, &entry_index) &&
      entry_index < WAFEX_EXT_CACHE_CAP) {
    struct WafexExtCacheEntry *entry = &cache->entries[entry_index];
    if (entry->valid != 0u && entry->handle == handle &&
        entry->table_slot == table_slot) {
      return entry;
    }
  }
  const uint32_t hi = cache->active_hi <= WAFEX_EXT_CACHE_CAP
                          ? cache->active_hi
                          : WAFEX_EXT_CACHE_CAP;
  uint32_t i;
  for (i = 0u; i < hi; ++i) {
    struct WafexExtCacheEntry *entry = &cache->entries[i];
    if (entry->valid != 0u && entry->handle == handle &&
        entry->table_slot == table_slot) {
      return entry;
    }
  }
  return 0;
}

static int describe_cached_entry(
    struct WafexExternalCodeCacheAdapter *adapter,
    const struct WafexExtCacheEntry *entry,
    struct WafexExternalCodeCacheBlockMetadata *metadata,
    uint32_t require_current_generation) {
  uint32_t length = entry_source_length(entry);
  uint32_t i;
  if (length == 0u || adapter->describe_block == 0) return 0;
  adapter_zero(metadata, sizeof(*metadata));
  if (!adapter->describe_block(adapter->describe_user_data, entry->guest_pc,
                               length, metadata)) {
    return 0;
  }
#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
  if (entry->page_count == 2u && metadata->page_count == 1u) {
    uint64_t p0 = adapter_entry_page_base(entry, 0u);
    uint64_t p1 = adapter_entry_page_base(entry, 1u);
    if (p1 != p0 && p1 != p0 + WAFEX_EXT_CACHE_ADAPTER_PAGE_SIZE &&
        adapter_page1_delta_valid(p0, p1)) {
      struct WafexExternalCodeCacheBlockMetadata meta_p2;
      adapter_zero(&meta_p2, sizeof(meta_p2));
      if (!adapter->describe_block(adapter->describe_user_data, p1, 1u,
                                   &meta_p2) ||
          meta_p2.as_id != entry->as_id ||
          meta_p2.mode != entry->mode ||
          meta_p2.page_count != 1u ||
          meta_p2.global_code_gen != metadata->global_code_gen ||
          meta_p2.pages[0].guest_page_base != p1) {
        return 0;
      }
      metadata->pages[1] = meta_p2.pages[0];
      metadata->page_count = 2u;
      if (meta_p2.effective_writable != 0u ||
          meta_p2.pages[0].writable != 0u) {
        metadata->effective_writable = 1u;
      }
      if (meta_p2.need_data_cache_flush != 0u) {
        metadata->need_data_cache_flush = 1u;
      }
    }
  }
#endif
  if (metadata->as_id != entry->as_id || metadata->mode != entry->mode ||
      metadata->page_count != entry->page_count || entry->writable != 0u ||
      adapter->cache->need_data_cache_flush != 0u ||
      adapter->cache->force_single_step != 0u ||
      metadata->effective_writable != 0u ||
      metadata->need_data_cache_flush != 0u ||
      (require_current_generation != 0u &&
       metadata->global_code_gen != entry->code_gen)) {
    return 0;
  }
  for (i = 0u; i < metadata->page_count; ++i) {
    uint64_t expected_base = adapter_entry_page_base(entry, i);
    if (metadata->pages[i].guest_page_base != expected_base ||
        metadata->pages[i].writable != 0u ||
        (require_current_generation != 0u &&
         (metadata->pages[i].phys_pfn != entry->phys_pfn[i] ||
          metadata->pages[i].page_generation !=
              entry->page_generation[i]))) {
      return 0;
    }
  }
  return 1;
}

static int describe_mtrack_cached_entry(
    struct WafexExternalCodeCacheAdapter *adapter,
    const struct WafexExtCacheEntry *entry) {
  WafexExternalMMBlockMetadataV1 metadata;
  uint32_t guarded = 0u;
  const uint32_t length = entry_source_length(entry);
  if (adapter == 0 || adapter->cache == 0 || entry == 0 || length == 0u ||
      length > WAFEX_SNAPSHOT_DISPATCH_MAX_GUEST_BYTES ||
      adapter->mtrack_enabled == 0u || adapter->mtrack_stage2_enabled == 0u ||
      adapter->describe_block_v1 == 0 ||
      adapter->mark_code_pages_and_check_gen_v1 == 0) {
    return 0;
  }
  const uint32_t entry_index =
      (uint32_t)(entry - adapter->cache->entries);
  if (entry_index >= WAFEX_EXT_CACHE_CAP ||
      adapter->cache->mtrack_entries[entry_index].valid == 0u) {
    return 0;
  }
  adapter_zero(&metadata, sizeof(metadata));
  metadata.struct_size = sizeof(metadata);
  metadata.abi_version = WAFEX_EXTERNALMM_MTRACK_ABI_V1;
  if (!adapter->describe_block_v1(adapter->describe_block_v1_user_data,
                                  entry->guest_pc, length, &metadata) ||
      !mtrack_metadata_valid(&metadata, entry->guest_pc, length, 0u,
                             &guarded) ||
      metadata.asid != entry->as_id || metadata.mode != entry->mode ||
      metadata.global_code_gen != entry->code_gen ||
      metadata.page_count != entry->page_count ||
      metadata.need_data_cache_flush != 0u ||
      adapter->cache->need_data_cache_flush != 0u ||
      adapter->cache->force_single_step != 0u) {
    return 0;
  }
  for (uint32_t i = 0u; i < metadata.page_count; ++i) {
    const WafexExternalMMPageDescV1 *saved =
        &adapter->cache->mtrack_entries[entry_index].pages[i];
    if (!mtrack_page_equal(&metadata.pages[i], saved) ||
        metadata.pages[i].phys_pfn != entry->phys_pfn[i] ||
        metadata.pages[i].content_gen != entry->page_generation[i]) {
      return 0;
    }
  }
  if (!adapter->mark_code_pages_and_check_gen_v1(
          adapter->mark_code_pages_user_data, metadata.asid, metadata.pages,
          metadata.page_count) ||
      !WafexExtCachePrepareBlockMTrackV1(adapter->cache, &metadata,
                                         entry->guest_pc, 0u)) {
    return 0;
  }
  adapter->lookup_prepared = 1u;
  return 1;
}

static void clear_tail_target(
    struct WafexExternalCodeCacheAdapter *adapter, uint64_t from_handle,
    uint64_t from_table_slot, uint32_t exit_index,
    uint32_t *tail_cache_slot) {
  if (tail_cache_slot == 0) return;
  if (adapter != 0 && adapter->cache != 0 &&
      adapter->enable_direct_chaining != 0u) {
    (void)WafexExtCacheChainClearSlot(adapter->cache, from_handle,
                                      from_table_slot, exit_index,
                                      tail_cache_slot);
  } else {
    *tail_cache_slot = 0u;
  }
}
#endif

uint32_t WafexExternalCodeCacheAdapterResolveTailTarget(
    struct WafexExternalCodeCacheAdapter *adapter, uint64_t from_handle,
    uint64_t from_table_slot, uint32_t exit_index, uint64_t target_pc,
    uint32_t *tail_cache_slot) WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
  struct WafexExternalCodeCacheBlockMetadata metadata;
  uint64_t cur_as_id;
  uint64_t cur_mode;
  uint64_t cur_code_gen;
  struct WafexExtCacheEntry *source;
  const struct WafexExtCacheEntry *target;
  uint64_t ignored_epoch = 0u;
  uint32_t ignored_flags = 0u;
  uint64_t target_handle = 0u;
  uint64_t target_slot = 0u;
  WafexSnapshotBlock target_function = 0;
  unsigned target_count = 0u;
  unsigned target_writable = 0u;
  uint64_t first_target_handle;
  uint64_t first_target_slot;
  int lookup;

  if (tail_cache_slot == 0) return 0u;
  *tail_cache_slot = 0u;
  if (adapter == 0 || adapter->cache == 0 ||
      adapter->enable_direct_chaining == 0u ||
      adapter->cache->chain_enabled == 0u || from_handle == 0u ||
      !valid_slot(from_table_slot)) {
    return 0u;
  }
  if (!WafexExternalCodeCacheAdapterSyncInvalidation(
          adapter, &ignored_epoch, &ignored_flags)) {
    clear_tail_target(adapter, from_handle, from_table_slot, exit_index,
                      tail_cache_slot);
    return 0u;
  }

  if (adapter->mtrack_stage2_enabled != 0u) {
    if (!WafexExternalCodeCacheAdapterPrepareBlockV1(
            adapter, target_pc, 1u, 0u, 0u)) {
      clear_tail_target(adapter, from_handle, from_table_slot, exit_index,
                        tail_cache_slot);
      return 0u;
    }
    if (adapter->cache->prepared.valid == 0u) {
      clear_tail_target(adapter, from_handle, from_table_slot, exit_index,
                        tail_cache_slot);
      return 0u;
    }
    cur_as_id = adapter->cache->prepared.as_id;
    cur_mode = adapter->cache->prepared.mode;
    cur_code_gen = adapter->cache->prepared.code_gen;
  } else {
    adapter_zero(&metadata, sizeof(metadata));
    if (!adapter->describe_block(adapter->describe_user_data, target_pc, 1u,
                                 &metadata) ||
        metadata.as_id == 0u ||
        metadata.as_id != adapter->cache->last_as_id ||
        metadata.global_code_gen != adapter->cache->last_code_gen ||
        metadata.page_count != 1u ||
        metadata.effective_writable != 0u ||
        metadata.need_data_cache_flush != 0u ||
        adapter->cache->need_data_cache_flush != 0u ||
        adapter->cache->force_single_step != 0u ||
        metadata.pages[0].writable != 0u ||
        !WafexExtCachePrepareBlock(
            adapter->cache, metadata.as_id, metadata.mode, target_pc,
            metadata.global_code_gen, metadata.pages, metadata.page_count,
            0u, metadata.effective_writable,
            metadata.need_data_cache_flush)) {
      clear_tail_target(adapter, from_handle, from_table_slot, exit_index,
                        tail_cache_slot);
      return 0u;
    }
    adapter->lookup_prepared = 1u;
    cur_as_id = metadata.as_id;
    cur_mode = metadata.mode;
    cur_code_gen = metadata.global_code_gen;
  }
  lookup = WafexExternalCodeCacheAdapterLookupBlock(
      adapter, target_pc, 0xffffffffu, &target_handle, &target_slot,
      &target_function, &target_count, &target_writable);
  if (lookup != WafexPersistentBlockReady || target_handle == 0u ||
      !valid_slot(target_slot) || target_function == 0 || target_count == 0u ||
      target_writable != 0u ||
      (target = WafexExtCacheFindPreparedEntry(
           adapter->cache, cur_as_id, cur_mode, target_pc, target_handle,
           target_slot)) == 0 ||
      target->as_id != cur_as_id ||
      target->mode != cur_mode || target->guest_pc != target_pc) {
    clear_tail_target(adapter, from_handle, from_table_slot, exit_index,
                      tail_cache_slot);
    return 0u;
  }

  if (adapter->mtrack_stage2_enabled != 0u) {
    first_target_handle = target_handle;
    first_target_slot = target_slot;
    if (!describe_mtrack_cached_entry(adapter, target)) {
      clear_tail_target(adapter, from_handle, from_table_slot, exit_index,
                        tail_cache_slot);
      return 0u;
    }
    target_handle = 0u;
    target_slot = 0u;
    target_function = 0;
    target_count = 0u;
    target_writable = 0u;
    lookup = WafexExternalCodeCacheAdapterLookupBlock(
        adapter, target_pc, 0xffffffffu, &target_handle, &target_slot,
        &target_function, &target_count, &target_writable);
    target = WafexExtCacheFindPreparedEntry(
        adapter->cache, cur_as_id, cur_mode, target_pc, target_handle,
        target_slot);
    if (lookup != WafexPersistentBlockReady ||
        target_handle != first_target_handle || target_slot != first_target_slot ||
        target == 0 || target->code_gen != cur_code_gen ||
        target->guest_pc != target_pc || target_function == 0 ||
        target_count == 0u ||
        target_writable != 0u) {
      clear_tail_target(adapter, from_handle, from_table_slot, exit_index,
                        tail_cache_slot);
      return 0u;
    }
  }
  cur_as_id = target->as_id;
  cur_mode = target->mode;
  cur_code_gen = target->code_gen;

  if (adapter->mtrack_stage2_enabled == 0u && target->page_count > 1u) {
    uint32_t src_len = entry_source_length(target);
    uint64_t p0 = adapter_entry_page_base(target, 0u);
    uint64_t p1 = adapter_entry_page_base(target, 1u);
    if (target->page_count == 2u && src_len != 0u &&
        p1 != p0 && p1 != p0 + WAFEX_EXT_CACHE_ADAPTER_PAGE_SIZE &&
        ((target->guest_pc & (WAFEX_EXT_CACHE_ADAPTER_PAGE_SIZE - 1ull)) +
         (uint64_t)src_len) <= WAFEX_EXT_CACHE_ADAPTER_PAGE_SIZE &&
        adapter_page1_delta_valid(p0, p1)) {
      // Fast path for non-contiguous 2-page branch targets: page 0 was already
      // validated by PrepareBlock + LookupBlock above, and source bytes are
      // strictly confined to page 0. Validate only page 1 directly (saves 1
      // describe_block walk + 1 PrepareBlock + 1 LookupBlock/resolve_slot).
      adapter_zero(&metadata, sizeof(metadata));
      if (!adapter->describe_block(adapter->describe_user_data, p1, 1u,
                                   &metadata) ||
          metadata.as_id != cur_as_id ||
          metadata.mode != cur_mode ||
          metadata.page_count != 1u ||
          metadata.global_code_gen != cur_code_gen ||
          metadata.effective_writable != 0u ||
          metadata.need_data_cache_flush != 0u ||
          adapter->cache->need_data_cache_flush != 0u ||
          adapter->cache->force_single_step != 0u ||
          metadata.pages[0].guest_page_base != p1 ||
          metadata.pages[0].writable != 0u ||
          metadata.pages[0].phys_pfn != target->phys_pfn[1] ||
          metadata.pages[0].page_generation != target->page_generation[1]) {
        clear_tail_target(adapter, from_handle, from_table_slot, exit_index,
                          tail_cache_slot);
        return 0u;
      }
    } else {
      first_target_handle = target_handle;
      first_target_slot = target_slot;
      if (!describe_cached_entry(adapter, target, &metadata, 0u) ||
          !WafexExtCachePrepareBlock(
              adapter->cache, metadata.as_id, metadata.mode, target_pc,
              metadata.global_code_gen, metadata.pages, metadata.page_count, 0u,
              metadata.effective_writable, metadata.need_data_cache_flush)) {
        clear_tail_target(adapter, from_handle, from_table_slot, exit_index,
                          tail_cache_slot);
        return 0u;
      }
      adapter->lookup_prepared = 1u;
      lookup = WafexExternalCodeCacheAdapterLookupBlock(
          adapter, target_pc, 0xffffffffu, &target_handle, &target_slot,
          &target_function, &target_count, &target_writable);
      if (lookup != WafexPersistentBlockReady ||
          target_handle != first_target_handle ||
          target_slot != first_target_slot || target_function == 0 ||
          target_count == 0u || target_writable != 0u) {
        clear_tail_target(adapter, from_handle, from_table_slot, exit_index,
                          tail_cache_slot);
        return 0u;
      }
    }
  }

  if (target->handle == from_handle && target->table_slot == from_table_slot) {
    source = (struct WafexExtCacheEntry *)target;
  } else {
    source = find_entry_by_handle_slot(adapter->cache, from_handle,
                                       from_table_slot);
  }
  if (source == 0 || source->as_id != cur_as_id ||
      source->mode != cur_mode || source->code_gen != cur_code_gen ||
      (adapter->mtrack_stage2_enabled != 0u
           ? !describe_mtrack_cached_entry(adapter, source)
           : !describe_cached_entry(adapter, source, &metadata, 1u))) {
    clear_tail_target(adapter, from_handle, from_table_slot, exit_index,
                      tail_cache_slot);
    return 0u;
  }

  const uint32_t source_index =
      (uint32_t)(source - adapter->cache->entries);
  const uint32_t target_index =
      (uint32_t)(target - adapter->cache->entries);
  if (!WafexExtCacheChainRegisterEntries(
          adapter->cache, source_index, target_index, exit_index,
          tail_cache_slot)) {
    clear_tail_target(adapter, from_handle, from_table_slot, exit_index,
                      tail_cache_slot);
    return 0u;
  }
  return (uint32_t)target_slot;
#else
  (void)adapter;
  (void)from_handle;
  (void)from_table_slot;
  (void)exit_index;
  (void)target_pc;
  if (tail_cache_slot != 0) *tail_cache_slot = 0u;
  return 0u;
#endif
}

int WafexExternalCodeCacheAdapterRegisterDirectLink(
    struct WafexExternalCodeCacheAdapter *adapter, uint64_t from_handle,
    uint64_t from_table_slot, uint32_t exit_index, uint64_t target_handle,
    uint64_t target_table_slot, uint32_t *tail_cache_slot)
    WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  if (adapter == 0 || adapter->cache == 0) {
    if (tail_cache_slot != 0) *tail_cache_slot = 0u;
    return 0;
  }
#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
  if (adapter->mtrack_enabled != 0u) {
    struct WafexExtCacheEntry *source =
        find_entry_by_handle_slot(adapter->cache, from_handle, from_table_slot);
    struct WafexExtCacheEntry *target =
        find_entry_by_handle_slot(adapter->cache, target_handle,
                                  target_table_slot);
    uint32_t source_mtrack = 0u;
    uint32_t target_mtrack = 0u;
    if (source != 0 && source->valid != 0u) {
      const uint32_t i = (uint32_t)(source - adapter->cache->entries);
      source_mtrack = adapter->cache->mtrack_entries[i].valid;
    }
    if (target != 0 && target->valid != 0u) {
      const uint32_t i = (uint32_t)(target - adapter->cache->entries);
      target_mtrack = adapter->cache->mtrack_entries[i].valid;
    }
    if ((source_mtrack != 0u || target_mtrack != 0u) &&
        (source_mtrack == 0u || target_mtrack == 0u ||
         adapter->mtrack_stage2_enabled == 0u ||
         !describe_mtrack_cached_entry(adapter, source) ||
         !describe_mtrack_cached_entry(adapter, target))) {
      if (tail_cache_slot != 0) *tail_cache_slot = 0u;
      return 0;
    }
  }
#endif
  return WafexExtCacheChainRegister(
      adapter->cache, from_handle, from_table_slot, exit_index, target_handle,
      target_table_slot, tail_cache_slot);
}

int WafexExternalCodeCacheAdapterResolveDirectLink(
    struct WafexExternalCodeCacheAdapter *adapter, uint64_t from_handle,
    uint64_t from_table_slot, uint32_t exit_index, uint64_t *out_target_handle,
    uint32_t *out_target_table_slot, uint64_t *out_chain_epoch)
    WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  if (adapter == 0 || adapter->cache == 0) {
    if (out_target_handle != 0) *out_target_handle = 0u;
    if (out_target_table_slot != 0) *out_target_table_slot = 0u;
    if (out_chain_epoch != 0) *out_chain_epoch = 0u;
    return 0;
  }
  return WafexExtCacheChainResolve(
      adapter->cache, from_handle, from_table_slot, exit_index,
      out_target_handle, out_target_table_slot, out_chain_epoch);
}

uint64_t WafexExternalCodeCacheAdapterChainEpoch(
    const struct WafexExternalCodeCacheAdapter *adapter)
    WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  return adapter != 0 ? WafexExtCacheChainGetEpoch(adapter->cache) : 0u;
}

uint32_t WafexExternalCodeCacheAdapterActiveLinks(
    const struct WafexExternalCodeCacheAdapter *adapter)
    WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  return adapter != 0 ? WafexExtCacheChainGetActive(adapter->cache) : 0u;
}

const uint64_t *WafexExternalCodeCacheAdapterTailEpochPtr(
    const struct WafexExternalCodeCacheAdapter *adapter)
    WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  if (adapter == 0 || adapter->cache == 0) return 0;
  return WafexExtCacheGetTailEpochPtr(adapter->cache);
}

#if WAFEX_EXT_CACHE_BATCH_GROUPS
int WafexExternalCodeCacheAdapterInstallBatchGroup(
    struct WafexExternalCodeCacheAdapter *adapter, uint64_t as_id,
    uint64_t mode, uint64_t code_gen, uint64_t handle,
    const struct WafexExtCacheBatchMember *members, uint32_t count,
    uint32_t *out_entry_indices) WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  uint64_t evict_before;
  uint64_t evict_after;
  int ok;
  if (adapter == 0 || adapter->cache == 0) return 0;
  if (adapter->force_transient_once != 0u) {
    if (handle != 0u) {
      uint32_t released = 0u;
      bump_tail_epoch(adapter);
      (void)release_batch(adapter, &handle, 1u, &released);
    }
    adapter->lookup_prepared = 0u;
    return 0;
  }
  evict_before = adapter->cache->stats.evictions;
  adapter->last_release_batch_succeeded = 1u;
  ok = WafexExtCacheInstallBatchGroup(adapter->cache, as_id, mode, code_gen,
                                      handle, members, count,
                                      out_entry_indices);
  evict_after = adapter->cache->stats.evictions;
  if (evict_after > evict_before) {
    adapter->z1_full_retries += (evict_after - evict_before);
  }
  adapter->lookup_prepared = 0u;
  publish_inline_epoch_flags(adapter);
  return ok;
}

int WafexExternalCodeCacheAdapterBindBatchGroup(
    struct WafexExternalCodeCacheAdapter *adapter,
    const uint32_t *entry_indices,
    uint32_t count) WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  if (adapter == 0 || adapter->cache == 0) return 0;
  return WafexExtCacheBindBatchGroup(adapter->cache, entry_indices, count);
}
#endif

void WafexExternalCodeCacheAdapterOnDataCacheFlush(void *opaque)
    WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  struct WafexExternalCodeCacheAdapter *adapter =
      (struct WafexExternalCodeCacheAdapter *)opaque;
  if (adapter == 0 || adapter->cache == 0) return;
  WafexExtCacheOnDataCacheFlush(adapter->cache);
  adapter->force_transient_once = 1u;
  publish_inline_epoch_flags(adapter);
}

int WafexExternalCodeCacheAdapterReleaseAll(void *opaque)
    WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT {
  struct WafexExternalCodeCacheAdapter *adapter =
      (struct WafexExternalCodeCacheAdapter *)opaque;
  int released;
  if (adapter == 0 || adapter->cache == 0) return 0;
  // Covers transient slots too, including the case where the index is empty.
  bump_tail_epoch(adapter);
  released = WafexExtCacheReleaseAll(adapter->cache);
  // Preserve the transient ledger when Z1 reports failure so the caller can
  // retry teardown without losing the only C1-side record of those handles.
  if (released) {
    adapter_zero(adapter->transient, sizeof(adapter->transient));
    adapter->active_transient = 0u;
    adapter->force_transient_once = 0u;
  }
  adapter->last_release_batch_succeeded = released != 0;
  publish_inline_epoch_flags(adapter);
  return released;
}

#undef WAFEX_EXT_CACHE_ADAPTER_SOURCE_NOEXCEPT
