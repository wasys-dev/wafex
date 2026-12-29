// SPDX-License-Identifier: MIT
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ExternalCodeCacheFreestanding.h"

#if !defined(WAFEX_EXT_CACHE_TEST_LOOKUP_PROBES)
#error "compile the cache implementation with lookup probe counters enabled"
#endif

extern uint32_t WafexExtCacheTestL1ProbeCount;
extern uint32_t WafexExtCacheTestHashProbeCount;

struct MockGlue {
  uint64_t next_handle;
  uint64_t next_slot;
  uint32_t resolve_calls;
  uint32_t released;
  uint32_t fail_resolves;
};

static int install_module(void *opaque, const uint8_t *bytes, uint32_t len,
                          uint64_t *out_handle, uint64_t *out_slot,
                          WafexSnapshotBlock *out_fn) {
  struct MockGlue *glue = (struct MockGlue *)opaque;
  (void)bytes;
  (void)len;
  *out_handle = ++glue->next_handle;
  *out_slot = ++glue->next_slot;
  *out_fn = (WafexSnapshotBlock)(uintptr_t)(0x100000u + *out_slot);
  return 1;
}

static int resolve_slot(void *opaque, uint64_t handle, uint64_t installed_slot,
                        uint64_t *out_slot, WafexSnapshotBlock *out_fn) {
  struct MockGlue *glue = (struct MockGlue *)opaque;
  (void)handle;
  glue->resolve_calls += 1u;
  if (glue->fail_resolves != 0u) {
    glue->fail_resolves -= 1u;
    return 0;
  }
  *out_slot = installed_slot;
  *out_fn = (WafexSnapshotBlock)(uintptr_t)(0x100000u + installed_slot);
  return 1;
}

static int release_batch(void *opaque, const uint64_t *handles,
                         uint32_t count, uint32_t *out_released) {
  struct MockGlue *glue = (struct MockGlue *)opaque;
  (void)handles;
  glue->released += count;
  *out_released = count;
  return 1;
}

static void prepare(struct WafexExtCache *cache, uint64_t pc) {
  struct WafexExtCachePage page;
  memset(&page, 0, sizeof(page));
  page.guest_page_base = pc & ~4095ull;
  page.phys_pfn = 0xabcdu;
  page.page_generation = 7u;
  assert(WafexExtCachePrepareBlock(cache, 3u, 0u, pc, 7u, &page, 1u, 1u,
                                   0u, 0u));
}

int main(void) {
  const uint64_t pc = 0x400120u;
  const unsigned char bytes[] = {0x00, 0x61, 0x73, 0x6d};
  struct WafexExtCache *cache =
      (struct WafexExtCache *)calloc(1u, sizeof(*cache));
  assert(cache != 0);

  struct MockGlue mock = {0};
  struct WafexExtCacheGlue glue;
  memset(&glue, 0, sizeof(glue));
  glue.user_data = &mock;
  glue.install_module = install_module;
  glue.resolve_slot = resolve_slot;
  glue.release_batch = release_batch;
  WafexExtCacheInit(cache, &glue);
  WafexExtCacheSetEnabled(cache, 1u);

  prepare(cache, pc);
  assert(WafexExtCacheRecordPreparedSource(cache, pc, bytes, sizeof(bytes)));
  uint64_t handle = 0u;
  uint64_t slot = 0u;
  WafexSnapshotBlock fn = 0;
  unsigned count = 0u;
  unsigned persistent = 0u;
  assert(WafexExtCacheInstallBlock(cache, pc, bytes, sizeof(bytes), 1u, 0u,
                                   &handle, &slot, &fn, &count,
                                   &persistent) == WafexPersistentBlockReady);
  assert(persistent == 1u && handle != 0u && slot != 0u && fn != 0);
  prepare(cache, pc);

  unsigned writable = 0u;
  WafexExtCacheTestL1ProbeCount = 0u;
  WafexExtCacheTestHashProbeCount = 0u;
  assert(WafexExtCacheLookupBlockWithSnapshot(
             cache, pc, 1u, bytes, sizeof(bytes), &handle, &slot, &fn, &count,
             &writable) == WafexPersistentBlockReady);
  const uint32_t first_l1 = WafexExtCacheTestL1ProbeCount;
  const uint32_t first_hash = WafexExtCacheTestHashProbeCount;
#if defined(WAFEX_EXT_CACHE_TEST_EXPECT_BASELINE)
  assert(WafexExtCacheTestL1ProbeCount == 3u);
  assert(WafexExtCacheTestHashProbeCount == 2u);
#else
  assert(WafexExtCacheTestL1ProbeCount == 1u);
  assert(WafexExtCacheTestHashProbeCount == 1u);
#endif
  assert(handle != 0u && slot != 0u && fn != 0);
  assert(count == 1u && writable == 0u && mock.resolve_calls == 1u);
  assert(cache->prepared.source_hash_valid == 1u);
  assert(cache->prepared.source_ptr == bytes);
  assert(cache->prepared.source_hash_from_lookup == 1u);

  WafexExtCacheTestL1ProbeCount = 0u;
  WafexExtCacheTestHashProbeCount = 0u;
  assert(WafexExtCacheLookupBlockWithSnapshot(
             cache, pc, 1u, bytes, sizeof(bytes), &handle, &slot, &fn, &count,
             &writable) == WafexPersistentBlockReady);
  const uint32_t warm_l1 = WafexExtCacheTestL1ProbeCount;
  const uint32_t warm_hash = WafexExtCacheTestHashProbeCount;
#if defined(WAFEX_EXT_CACHE_TEST_EXPECT_BASELINE)
  assert(WafexExtCacheTestL1ProbeCount == 2u);
#else
  assert(WafexExtCacheTestL1ProbeCount == 1u);
#endif
  assert(WafexExtCacheTestHashProbeCount == 0u);
  assert(handle != 0u && slot != 0u && fn != 0);
  assert(count == 1u && writable == 0u && mock.resolve_calls == 2u);

  mock.fail_resolves = 1u;
  WafexExtCacheTestL1ProbeCount = 0u;
  WafexExtCacheTestHashProbeCount = 0u;
  assert(WafexExtCacheLookupBlockWithSnapshot(
             cache, pc, 1u, bytes, sizeof(bytes), &handle, &slot, &fn, &count,
             &writable) == WafexPersistentBlockMiss);
  const uint32_t failed_l1 = WafexExtCacheTestL1ProbeCount;
  const uint32_t failed_hash = WafexExtCacheTestHashProbeCount;
#if defined(WAFEX_EXT_CACHE_TEST_EXPECT_BASELINE)
  assert(WafexExtCacheTestL1ProbeCount == 2u);
#else
  assert(WafexExtCacheTestL1ProbeCount == 1u);
#endif
  assert(WafexExtCacheTestHashProbeCount == 1u);
  assert(handle == 0u && slot == 0u && fn == 0 && count == 0u && writable == 0u);
  assert(mock.resolve_calls == 3u && mock.released == 1u);
  assert(cache->active == 0u && cache->stats.stale_replaces == 1u);

  // A failed VA hit must still fall through to a same-PFN RO candidate.
  struct WafexExtCache *rebind_cache =
      (struct WafexExtCache *)calloc(1u, sizeof(*rebind_cache));
  assert(rebind_cache != 0);
  struct MockGlue rebind_mock = {0};
  struct WafexExtCacheGlue rebind_glue;
  memset(&rebind_glue, 0, sizeof(rebind_glue));
  rebind_glue.user_data = &rebind_mock;
  rebind_glue.install_module = install_module;
  rebind_glue.resolve_slot = resolve_slot;
  rebind_glue.release_batch = release_batch;
  WafexExtCacheInit(rebind_cache, &rebind_glue);
  WafexExtCacheSetEnabled(rebind_cache, 1u);

  const uint64_t alternate_pc = pc;
  struct WafexExtCachePage alternate_page;
  memset(&alternate_page, 0, sizeof(alternate_page));
  alternate_page.guest_page_base = alternate_pc & ~4095ull;
  alternate_page.phys_pfn = 0xabcdu;
  alternate_page.page_generation = 7u;
  assert(WafexExtCachePrepareBlock(rebind_cache, 4u, 0u, alternate_pc, 7u,
                                   &alternate_page, 1u, 1u, 0u, 0u));
  assert(WafexExtCacheRecordPreparedSource(rebind_cache, alternate_pc, bytes,
                                           sizeof(bytes)));
  uint64_t alternate_handle = 0u;
  uint64_t alternate_slot = 0u;
  WafexSnapshotBlock alternate_fn = 0;
  unsigned alternate_count = 0u;
  unsigned alternate_persistent = 0u;
  assert(WafexExtCacheInstallBlock(
             rebind_cache, alternate_pc, bytes, sizeof(bytes), 1u, 0u,
             &alternate_handle, &alternate_slot, &alternate_fn,
             &alternate_count, &alternate_persistent) ==
         WafexPersistentBlockReady);
  assert(alternate_persistent == 1u && alternate_handle != 0u);

  prepare(rebind_cache, pc);
  assert(WafexExtCacheRecordPreparedSource(rebind_cache, pc, bytes,
                                           sizeof(bytes)));
  uint64_t current_handle = 0u;
  uint64_t current_slot = 0u;
  WafexSnapshotBlock current_fn = 0;
  unsigned current_count = 0u;
  unsigned current_persistent = 0u;
  assert(WafexExtCacheInstallBlock(
             rebind_cache, pc, bytes, sizeof(bytes), 1u, 0u, &current_handle,
             &current_slot, &current_fn, &current_count, &current_persistent) ==
         WafexPersistentBlockReady);
  assert(current_persistent == 1u && current_handle != alternate_handle);

  WafexExtCacheUnbindAllMappings(rebind_cache);
  prepare(rebind_cache, pc);
  assert(WafexExtCacheLookupBlockWithSnapshot(
             rebind_cache, pc, 1u, bytes, sizeof(bytes), &handle, &slot, &fn,
             &count, &writable) == WafexPersistentBlockReady);
  const uint64_t initially_rebound_handle = handle;
  assert(initially_rebound_handle == alternate_handle ||
         initially_rebound_handle == current_handle);

  prepare(rebind_cache, pc);
  rebind_mock.fail_resolves = 1u;
  WafexExtCacheTestL1ProbeCount = 0u;
  WafexExtCacheTestHashProbeCount = 0u;
  assert(WafexExtCacheLookupBlockWithSnapshot(
             rebind_cache, pc, 1u, bytes, sizeof(bytes), &handle, &slot, &fn,
             &count, &writable) == WafexPersistentBlockReady);
  const uint32_t rebind_l1 = WafexExtCacheTestL1ProbeCount;
  const uint32_t rebind_hash = WafexExtCacheTestHashProbeCount;
#if defined(WAFEX_EXT_CACHE_TEST_EXPECT_BASELINE)
  assert(rebind_l1 == 3u);
#else
  assert(rebind_l1 == 2u);
#endif
  assert(rebind_hash == 1u);
  assert(handle != initially_rebound_handle &&
         (handle == alternate_handle || handle == current_handle));
  assert(slot != 0u && fn != 0 && count == 1u && writable == 0u);
  assert(rebind_mock.resolve_calls == 3u && rebind_mock.released == 1u);
  assert(rebind_cache->active == 1u &&
         rebind_cache->stats.pfn_rebind_hits == 2u &&
         rebind_cache->stats.stale_replaces == 1u &&
         rebind_cache->stats.misses == 1u && rebind_cache->stats.hits == 2u);

#if defined(WAFEX_EXT_CACHE_ABSENT_VA_FAST_MISS) && WAFEX_EXT_CACHE_ABSENT_VA_FAST_MISS
  /* No virtual-page candidate: one L1 probe, no hash probe or retained snapshot.
   * Search for a page with an empty presence bucket rather than assuming a
   * particular hash distribution. */
  uint64_t absent_pc = 0u;
  for (uint64_t page = 1u; page <= 4096u; ++page) {
    const uint64_t cold = pc + page * 4096u;
    prepare(rebind_cache, cold);
    WafexExtCacheTestL1ProbeCount = WafexExtCacheTestHashProbeCount = 0u;
    const uint64_t misses = rebind_cache->stats.misses;
    assert(WafexExtCacheLookupBlockWithSnapshot(
               rebind_cache, cold, 1u, bytes, sizeof(bytes), &handle, &slot,
               &fn, &count, &writable) == WafexPersistentBlockMiss);
    assert(rebind_cache->stats.misses == misses + 1u);
    assert(handle == 0u && slot == 0u && fn == 0 && count == 0u &&
           writable == 0u && rebind_cache->prepared.source_hash_valid == 0u &&
           rebind_cache->prepared.source_ptr == 0);
    if (WafexExtCacheTestL1ProbeCount == 1u && !WafexExtCacheTestHashProbeCount) {
      absent_pc = cold;
      break;
    }
  }
  assert(absent_pc != 0u);

  /* A different PC on a present page must take the full lookup path. */
  prepare(rebind_cache, pc + 1u);
  WafexExtCacheTestL1ProbeCount = WafexExtCacheTestHashProbeCount = 0u;
  assert(WafexExtCacheLookupBlockWithSnapshot(
             rebind_cache, pc + 1u, 1u, bytes, sizeof(bytes), &handle, &slot,
             &fn, &count, &writable) == WafexPersistentBlockMiss);
  assert(WafexExtCacheTestL1ProbeCount != 0u &&
         WafexExtCacheTestHashProbeCount != 0u);

  /* Unbound entries must remain visible to the cross-ASID rebind path. */
  WafexExtCacheUnbindAllMappings(rebind_cache);
  prepare(rebind_cache, pc);
  assert(WafexExtCacheLookupBlockWithSnapshot(
             rebind_cache, pc, 1u, bytes, sizeof(bytes), &handle, &slot,
             &fn, &count, &writable) == WafexPersistentBlockReady);
  assert(handle != 0u && slot != 0u && fn != 0 && count == 1u);

  /* Conservative collision/saturation: a nonzero hint may only fall back
   * to the original checks, never manufacture a hit. */
  memset(rebind_cache->va_presence, 0xff, sizeof(rebind_cache->va_presence));
  memset(rebind_cache->va_presence2, 0xff, sizeof(rebind_cache->va_presence2));
  prepare(rebind_cache, absent_pc);
  WafexExtCacheTestL1ProbeCount = WafexExtCacheTestHashProbeCount = 0u;
  assert(WafexExtCacheLookupBlockWithSnapshot(
             rebind_cache, absent_pc, 1u, bytes, sizeof(bytes), &handle, &slot,
             &fn, &count, &writable) == WafexPersistentBlockMiss);
  assert(WafexExtCacheTestL1ProbeCount != 0u &&
         WafexExtCacheTestHashProbeCount != 0u);
  prepare(rebind_cache, absent_pc);
  assert(WafexExtCacheLookupBlockWithSnapshot(
             rebind_cache, absent_pc, 1u, bytes, sizeof(bytes), 0, &slot,
             &fn, &count, &writable) == WafexPersistentBlockError);
#endif

  printf("PASS snapshot-resolve probes: first L1=%u hash=%u; warm L1=%u hash=%u;\n",
         first_l1, first_hash, warm_l1, warm_hash);
  printf("failed resolve L1=%u hash=%u\n", failed_l1, failed_hash);
  printf("same-PFN retry L1=%u hash=%u\n", rebind_l1, rebind_hash);
  free(rebind_cache);
  free(cache);
  return 0;
}
