// SPDX-License-Identifier: MIT
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ExternalCodeCacheFreestanding.h"

#if defined(WAFEX_EXT_CACHE_TEST_ALLOC_PROBES)
extern uint32_t WafexExtCacheTestAllocProbeCount;
#endif

struct MockGlueState {
  uint64_t next_handle;
  uint64_t next_slot;
  uint64_t live_count;
  uint64_t released_count;
  uint64_t release_batches;
  uint64_t release_all_calls;
  uint64_t dcache_flushes;
  uint64_t epoch_bumps;
  uint64_t last_event_seq;
  uint64_t bump_before_release_ok;
  uint64_t last_bump_epoch;
  uint64_t last_release_epoch;
  int resolve_fail_handle;

  struct WafexExtCacheInvEvent queued[16];
  uint32_t queued_count;
  uint32_t queued_overflow;
  uint64_t cur_as_id;
  uint64_t cur_code_gen;
};

static int mock_poll(void *user_data, struct WafexExtCacheInvEvent *out_events,
                     uint32_t max_events, uint32_t *out_count,
                     uint32_t *out_overflowed, uint64_t *out_as_id,
                     uint64_t *out_global_code_gen) {
  struct MockGlueState *st = (struct MockGlueState *)user_data;
  uint32_t n = st->queued_count;
  if (n > max_events) {
    n = max_events;
  }
  for (uint32_t i = 0; i < n; ++i) {
    out_events[i] = st->queued[i];
  }
  *out_count = n;
  *out_overflowed = st->queued_overflow;
  *out_as_id = st->cur_as_id;
  *out_global_code_gen = st->cur_code_gen;
  st->queued_count = 0;
  st->queued_overflow = 0;
  return 0;
}

static int mock_install(void *user_data, const uint8_t *bytes, uint32_t len,
                        uint64_t *out_handle, uint64_t *out_table_slot,
                        WafexSnapshotBlock *out_fn) {
  struct MockGlueState *st = (struct MockGlueState *)user_data;
  (void)bytes;
  (void)len;
  uint64_t h = st->next_handle++;
  uint64_t s = st->next_slot++;
  *out_handle = h;
  *out_table_slot = s;
  *out_fn = (WafexSnapshotBlock)(uintptr_t)(0x100000ull + s);
  st->live_count += 1;
  return 1;
}

static int mock_resolve(void *user_data, uint64_t handle,
                        uint64_t installed_table_slot,
                        uint64_t *out_table_slot, WafexSnapshotBlock *out_fn) {
  struct MockGlueState *st = (struct MockGlueState *)user_data;
  if (st->resolve_fail_handle && (int)handle == st->resolve_fail_handle) {
    return 0;
  }
  *out_table_slot = installed_table_slot;
  *out_fn = (WafexSnapshotBlock)(uintptr_t)(0x100000ull + installed_table_slot);
  return 1;
}

static int mock_release_batch(void *user_data, const uint64_t *handles,
                              uint32_t count, uint32_t *out_released) {
  struct MockGlueState *st = (struct MockGlueState *)user_data;
  (void)handles;
  st->release_batches += 1;
  st->released_count += count;
  if (st->live_count >= count) {
    st->live_count -= count;
  } else {
    st->live_count = 0;
  }
  st->last_release_epoch = st->epoch_bumps;
  if (st->epoch_bumps == 0) {
    st->bump_before_release_ok = 0;
  }
  *out_released = count;
  return 1;
}

static int mock_release_all(void *user_data) {
  struct MockGlueState *st = (struct MockGlueState *)user_data;
  st->release_all_calls += 1;
  st->released_count += st->live_count;
  st->live_count = 0;
  return 1;
}

static void mock_flush_dcache(void *user_data) {
  struct MockGlueState *st = (struct MockGlueState *)user_data;
  st->dcache_flushes += 1;
}

static void mock_bump_epoch(void *user_data) {
  struct MockGlueState *st = (struct MockGlueState *)user_data;
  st->epoch_bumps += 1;
  st->last_bump_epoch = st->epoch_bumps;
}

static void init_mock(struct MockGlueState *st, struct WafexExtCacheGlue *g) {
  memset(st, 0, sizeof(*st));
  st->next_handle = 1;
  st->next_slot = 1;
  st->bump_before_release_ok = 1;
  st->cur_as_id = 1;
  st->cur_code_gen = 1;
  memset(g, 0, sizeof(*g));
  g->user_data = st;
  g->poll_invalidation = mock_poll;
  g->install_module = mock_install;
  g->resolve_slot = mock_resolve;
  g->release_batch = mock_release_batch;
  g->release_all = mock_release_all;
  g->flush_data_cache = mock_flush_dcache;
  g->bump_tail_epoch = mock_bump_epoch;
}

static void prepare_one(struct WafexExtCache *cache, uint64_t as_id,
                        uint64_t pc, uint64_t pfn, uint64_t code_gen,
                        uint32_t writable) {
  struct WafexExtCachePage pg;
  memset(&pg, 0, sizeof(pg));
  pg.guest_page_base = pc & ~4095ull;
  pg.phys_pfn = pfn;
  pg.page_generation = code_gen;
  pg.writable = writable;
  assert(WafexExtCachePrepareBlock(cache, as_id, 0, pc, code_gen, &pg, 1, 4,
                                   writable, 0) == 1);
}

#if WAFEX_EXT_CACHE_FRAME_PFN
// Exercises the trusted-certificate boundary with a mock installer. The
// compiler integration must separately prove its frame-relative modules.
static int frame_lookup(struct WafexExtCache *cache, uint64_t pc, uint64_t pfn,
                        uint64_t gen, uint64_t mode, uint32_t writable,
                        const unsigned char *source, unsigned len, unsigned limit,
                        uint64_t *handle, uint64_t *slot) {
  struct WafexExtCachePage pg = {0};
  pg.guest_page_base = pc & ~4095ull;
  pg.phys_pfn = pfn;
  pg.page_generation = gen;
  pg.writable = writable;
  assert(WafexExtCachePrepareBlock(cache, 1u, mode, pc, gen, &pg, 1u, 4u,
                                   writable, 0u));
  WafexSnapshotBlock fn = 0;
  unsigned count = 0u, wr = 0u;
  return WafexExtCacheLookupBlockWithSnapshot(cache, pc, limit, source, len,
                                               handle, slot, &fn, &count, &wr);
}

static void test_frame_reuse(struct WafexExtCache *cache) {
  struct MockGlueState st;
  struct WafexExtCacheGlue glue;
  init_mock(&st, &glue);
  WafexExtCacheInit(cache, &glue);
  WafexExtCacheSetEnabled(cache, 1u);
  uint64_t epoch = 0u, handle = 0u, slot = 0u, found = 0u, found_slot = 0u;
  uint32_t flags = 0u;
  unsigned count = 0u, persistent = 0u;
  WafexSnapshotBlock fn = 0;
  const unsigned char wasm[] = {0x00, 0x61, 0x73, 0x6d};
  const unsigned char good[] = {0x48, 0x89, 0xe5, 0xc3};
  unsigned char source[] = {0x48, 0x89, 0xe5, 0xc3};
  const uint64_t old_pc = 0x600123ull, new_pc = 0x700123ull, pfn = 77u;
  assert(WafexExtCacheSyncInvalidation(cache, &epoch, &flags));

  // An unmarked installation must never move to a different virtual PC.
  prepare_one(cache, 1u, old_pc, pfn, 1u, 0u);
  assert(WafexExtCacheRecordPreparedSource(cache, old_pc, source, sizeof(source)));
  assert(WafexExtCacheInstallBlock(cache, old_pc, wasm, sizeof(wasm), 16u, 0u,
                                    &handle, &slot, &fn, &count, &persistent)
         == WafexPersistentBlockReady && persistent == 1u);
  st.queued[0].kind = WafexExtCacheInvKernelWriteRebindable;
  st.queued_count = 1u;
  assert(WafexExtCacheSyncInvalidation(cache, &epoch, &flags));
  assert(frame_lookup(cache, new_pc, pfn, 1u, 0u, 0u, good, sizeof(good), 16u,
                      &found, &found_slot) == WafexPersistentBlockMiss);
  assert(WafexExtCacheReleaseAll(cache));

  prepare_one(cache, 1u, old_pc, pfn, 1u, 0u);
  assert(WafexExtCacheRecordPreparedSource(cache, old_pc, source, sizeof(source)));
  assert(WafexExtCacheInstallBlock(cache, old_pc, wasm, sizeof(wasm), 16u, 0u,
                                    &handle, &slot, &fn, &count, &persistent)
         == WafexPersistentBlockReady && persistent == 1u);
  assert(!WafexExtCacheCertifyFrameRelative(cache, 1u, 0u, old_pc, handle + 1u,
                                             slot, source, sizeof(source)));
  source[0] ^= 1u;
  assert(!WafexExtCacheCertifyFrameRelative(cache, 1u, 0u, old_pc, handle,
                                             slot, source, sizeof(source)));
  source[0] ^= 1u;
  assert(WafexExtCacheCertifyFrameRelative(cache, 1u, 0u, old_pc, handle,
                                            slot, source, sizeof(source)));
  assert(cache->frame_cert_count == 1u);
  // The certificate owns its bytes; an active entry cannot be rebound.
  source[0] ^= 1u;
  assert(frame_lookup(cache, new_pc, pfn, 1u, 0u, 0u, good, sizeof(good), 16u,
                      &found, &found_slot) == WafexPersistentBlockMiss);
  st.queued[0].kind = WafexExtCacheInvKernelWriteRebindable;
  st.queued_count = 1u;
  assert(WafexExtCacheSyncInvalidation(cache, &epoch, &flags));

  // Each rejection leaves the candidate usable for the subsequent positive.
  assert(frame_lookup(cache, new_pc, pfn, 1u, 0u, 0u, source, sizeof(source), 16u,
                      &found, &found_slot) == WafexPersistentBlockMiss);
  assert(frame_lookup(cache, new_pc, pfn, 1u, 0u, 0u, good, 3u, 16u,
                      &found, &found_slot) == WafexPersistentBlockMiss);
  assert(frame_lookup(cache, new_pc + 1u, pfn, 1u, 0u, 0u, good, sizeof(good),
                      16u, &found, &found_slot) == WafexPersistentBlockMiss);
  assert(frame_lookup(cache, new_pc, pfn + 1u, 1u, 0u, 0u, good, sizeof(good),
                      16u, &found, &found_slot) == WafexPersistentBlockMiss);
  assert(frame_lookup(cache, new_pc, pfn, 2u, 0u, 0u, good, sizeof(good), 16u,
                      &found, &found_slot) == WafexPersistentBlockMiss);
  assert(frame_lookup(cache, new_pc, pfn, 1u, 1u, 0u, good, sizeof(good), 16u,
                      &found, &found_slot) == WafexPersistentBlockMiss);
  assert(frame_lookup(cache, new_pc, pfn, 1u, 0u, 1u, good, sizeof(good), 16u,
                      &found, &found_slot) == WafexPersistentBlockMiss);
  assert(frame_lookup(cache, new_pc, pfn, 1u, 0u, 0u, good, sizeof(good), 3u,
                      &found, &found_slot) == WafexPersistentBlockMiss);
  assert(frame_lookup(cache, 0x700ffeull, pfn, 1u, 0u, 0u, good, sizeof(good),
                      16u, &found, &found_slot) == WafexPersistentBlockMiss);
  assert(frame_lookup(cache, new_pc, pfn, 1u, 0u, 0u, good, sizeof(good), 16u,
                      &found, &found_slot) == WafexPersistentBlockReady);
  assert(found == handle && found_slot == slot && cache->frame_rebind_hits == 1u);
  // The ordinary same-PC path must find the moved PFN index key.
  st.queued[0].kind = WafexExtCacheInvKernelWriteRebindable;
  st.queued_count = 1u;
  assert(WafexExtCacheSyncInvalidation(cache, &epoch, &flags));
  assert(frame_lookup(cache, new_pc, pfn, 1u, 0u, 0u, good, sizeof(good), 16u,
                      &found, &found_slot) == WafexPersistentBlockReady);
  assert(found == handle && found_slot == slot && cache->frame_rebind_hits == 1u);
  assert(WafexExtCacheInvalidatePhysRange(cache, pfn, pfn + 1u) == 1u);
  assert(cache->frame_cert_count == 0u);
  assert(WafexExtCacheReleaseAll(cache) && cache->frame_cert_count == 0u);
  // Explicit release of a certified installation also removes its indices.
  source[0] ^= 1u;
  prepare_one(cache, 1u, old_pc, pfn, 1u, 0u);
  assert(WafexExtCacheRecordPreparedSource(cache, old_pc, source, sizeof(source)));
  assert(WafexExtCacheInstallBlock(cache, old_pc, wasm, sizeof(wasm), 16u, 0u,
                                    &handle, &slot, &fn, &count, &persistent)
         == WafexPersistentBlockReady);
  assert(WafexExtCacheCertifyFrameRelative(cache, 1u, 0u, old_pc, handle,
                                            slot, source, sizeof(source)));
  cache->recheck_batch = 1u;
  st.queued[0] = (struct WafexExtCacheInvEvent){
      .kind = WafexExtCacheInvKernelWrite, .seq = ++st.cur_code_gen,
      .as_id = 1, .va_end = UINT64_MAX};
  st.queued_count = 1;
  assert(WafexExtCacheSyncInvalidation(cache, &epoch, &flags));
  const uint64_t gen = st.cur_code_gen;
  source[3] ^= 1u;
  assert(frame_lookup(cache, new_pc, pfn, gen, 0u, 0u, source, sizeof(source), 16u,
                      &found, &found_slot) == WafexPersistentBlockMiss);
  assert(frame_lookup(cache, new_pc, pfn, gen + 1u, 0u, 0u, good, sizeof(good), 16u,
                      &found, &found_slot) == WafexPersistentBlockMiss);
  assert(frame_lookup(cache, new_pc, pfn, gen, 0u, 0u, good, sizeof(good), 16u,
                      &found, &found_slot) == WafexPersistentBlockReady);
  assert(found == handle && found_slot == slot && cache->rechecked_slots == 1u);
  WafexExtCacheReleaseBlock(cache, handle, slot);
  assert(cache->frame_cert_count == 0u && cache->active == 0u);
  assert(WafexExtCacheReleaseAll(cache));
}
#endif

int main(void) {
  struct WafexExtCache *cache =
      (struct WafexExtCache *)calloc(1, sizeof(*cache));
  assert(cache != NULL);
  struct MockGlueState st;
  struct WafexExtCacheGlue glue;
  init_mock(&st, &glue);
  WafexExtCacheInit(cache, &glue);

  struct WafexPersistentDispatchHooks hooks;
  assert(WafexExtCachePopulateHooks(cache, &hooks) == 1);
  assert(hooks.version == WAFEX_PERSISTENT_DISPATCH_HOOKS_VERSION);
  assert(hooks.struct_size == sizeof(hooks));
  assert(hooks.enable_direct_chaining == 0u);

  const unsigned char bytes[4] = {0x00, 0x61, 0x73, 0x6d};
  uint64_t h = 0, slot = 0;
  WafexSnapshotBlock fn = 0;
  unsigned cnt = 0, wr = 0, pers = 0;

  // 1. Default-OFF behavior: installs transiently, never caches.
  prepare_one(cache, 1, 0x400000, 100, 1, 0);
  assert(hooks.install_block(hooks.opaque, 0x400000, bytes, 4, 16, 0, &h, &slot,
                             &fn, &cnt, &pers) == WafexPersistentBlockReady);
  assert(pers == 0u);
  hooks.release_block(hooks.opaque, h, slot);
  assert(cache->active == 0u);
  assert(st.live_count == 0u);

  // Enable cache.
  WafexExtCacheSetEnabled(cache, 1u);

  // 2. Duplicate (as_id, pc) stale-retire.
  prepare_one(cache, 1, 0x401000, 101, 1, 0);
  assert(hooks.install_block(hooks.opaque, 0x401000, bytes, 4, 16, 0, &h, &slot,
                             &fn, &cnt, &pers) == WafexPersistentBlockReady);
  assert(pers == 1u);
  uint64_t h1 = h;
  prepare_one(cache, 1, 0x401000, 101, 1, 0);
  assert(hooks.install_block(hooks.opaque, 0x401000, bytes, 4, 16, 0, &h, &slot,
                             &fn, &cnt, &pers) == WafexPersistentBlockReady);
  assert(pers == 1u && h != h1);
  assert(cache->active == 1u);
  assert(cache->stats.duplicate_retires == 1u);
  assert(st.epoch_bumps >= 2u);

  // 3. Full 16,384-entry fill + hit + clock eviction.
  assert(WafexExtCacheReleaseAll(cache) == 1);
  assert(cache->active == 0u && st.live_count == 0u);
#if defined(WAFEX_EXT_CACHE_TEST_ALLOC_PROBES) && WAFEX_EXT_CACHE_CAP >= 256u
  cache->clock_hand = 0u;
#endif
  for (uint32_t i = 0; i < WAFEX_EXT_CACHE_CAP; ++i) {
    uint64_t pc = 0x1000000ull + (uint64_t)i * 16ull;
    prepare_one(cache, 1, pc, 1000u + (i / 256u), 1, 0);
    assert(hooks.install_block(hooks.opaque, pc, bytes, 4, 16, 0, &h, &slot,
                               &fn, &cnt, &pers) == WafexPersistentBlockReady);
    assert(pers == 1u && slot >= 1u && slot <= 0xffffffffull);
  }
  assert(cache->active == WAFEX_EXT_CACHE_CAP);
  // Hit check.
  for (uint32_t i = 0; i < 64; ++i) {
    uint64_t pc = 0x1000000ull + (uint64_t)i * 16ull;
    prepare_one(cache, 1, pc, 1000u, 1, 0);
    assert(hooks.lookup_block(hooks.opaque, pc, 16, &h, &slot, &fn, &cnt,
                              &wr) == WafexPersistentBlockReady);
    assert(cnt == 4u && wr == 0u && fn != 0);
  }
  // Evict 128 entries.
  for (uint32_t i = 0; i < 128; ++i) {
    uint64_t pc = 0x2000000ull + (uint64_t)i * 16ull;
    prepare_one(cache, 1, pc, 2000u + i, 1, 0);
    assert(hooks.install_block(hooks.opaque, pc, bytes, 4, 16, 0, &h, &slot,
                               &fn, &cnt, &pers) == WafexPersistentBlockReady);
    assert(pers == 1u);
  }
  assert(cache->active == WAFEX_EXT_CACHE_CAP);
  assert(cache->stats.evictions == 128u);

#if defined(WAFEX_EXT_CACHE_TEST_ALLOC_PROBES) && WAFEX_EXT_CACHE_CAP >= 256u
  // Reproducible cold-hole probe comparison: create a high-index hole while
  // the cursor is at zero. The previous allocator inspected every occupied
  // slot before reaching this hole; retirement now points the cursor to it.
  cache->clock_hand = 0u;
  const uint32_t hole_start = WAFEX_EXT_CACHE_CAP - 256u;
  const uint64_t tail_pfn = 1000u + (WAFEX_EXT_CACHE_CAP - 1u) / 256u;
  assert(WafexExtCacheInvalidatePhysRange(cache, tail_pfn, tail_pfn + 1u) ==
         256u);
#if !defined(WAFEX_EXT_CACHE_TEST_EXPECT_BASELINE)
  assert(cache->clock_hand >= hole_start &&
         cache->entries[cache->clock_hand].valid == 0u);
#endif
  prepare_one(cache, 1, 0x2100000ull, 9000u, 1, 0);
  WafexExtCacheTestAllocProbeCount = 0u;
  assert(hooks.install_block(hooks.opaque, 0x2100000ull, bytes, 4, 16, 0, &h,
                             &slot, &fn, &cnt, &pers) ==
         WafexPersistentBlockReady);
  const uint32_t optimized_probes = WafexExtCacheTestAllocProbeCount;
  const uint32_t baseline_probes = hole_start + 1u;
  printf("ALLOC_SLOT_PROBES cap=%u baseline=%u observed=%u\n",
         (unsigned)WAFEX_EXT_CACHE_CAP, (unsigned)baseline_probes,
         (unsigned)optimized_probes);
  fflush(stdout);
#if defined(WAFEX_EXT_CACHE_TEST_EXPECT_BASELINE)
  assert(optimized_probes == baseline_probes);
#else
  assert(optimized_probes == 1u);
#endif
#endif

  // 4. Range invalidation.
  uint64_t epoch = 0;
  uint32_t flags = 0;
  st.queued[0].kind = WafexExtCacheInvFlushRange;
  st.queued[0].as_id = 1;
  st.queued[0].va_start = 0x1000000ull;
  st.queued[0].va_end = 0x1001000ull;
  st.queued_count = 1;
  assert(hooks.sync_invalidation(hooks.opaque, &epoch, &flags) == 1);
  assert(flags == 0u);
  assert(cache->active < WAFEX_EXT_CACHE_CAP);
  prepare_one(cache, 1, 0x1000000ull, 1000u, 1, 0);
  assert(hooks.lookup_block(hooks.opaque, 0x1000000ull, 16, &h, &slot, &fn,
                            &cnt, &wr) == WafexPersistentBlockMiss);

  // 5. WritableAlias (Order-B) invalidation by phys_pfn + forced single-step.
  st.queued[0].kind = WafexExtCacheInvWritableAlias;
  st.queued[0].as_id = 1;
  st.queued[0].va_start = 0;
  st.queued[0].va_end = 0;
  st.queued[0].phys_pfn = 2000u;
  st.queued_count = 1;
  assert(hooks.sync_invalidation(hooks.opaque, &epoch, &flags) == 1);
  assert((flags & WafexPersistentNeedDataCacheFlush) != 0u);
  assert(cache->stats.order_b_flushes == 1u);
  // While Order-B flush is pending, installs must be non-persistent single-step.
  prepare_one(cache, 1, 0x3000000ull, 3000u, 1, 0);
  assert(hooks.install_block(hooks.opaque, 0x3000000ull, bytes, 4, 16, 0, &h,
                             &slot, &fn, &cnt, &pers) ==
         WafexPersistentBlockReady);
  assert(pers == 0u);
  hooks.release_block(hooks.opaque, h, slot);
  // Complete Order-B flush.
  hooks.on_data_cache_flush(hooks.opaque);
  assert(st.dcache_flushes == 1u);
  assert(cache->force_single_step == 0u);

  // 6. KernelWrite invalidation flushes all.
  st.queued[0].kind = WafexExtCacheInvKernelWrite;
  st.queued[0].phys_pfn = 0u;
  st.queued[0].va_start = 0u;
  st.queued[0].va_end = 0u;
  st.queued_count = 1;
  assert(hooks.sync_invalidation(hooks.opaque, &epoch, &flags) == 1);
  assert(cache->active == 0u && st.live_count == 0u);

  // 7. AS switch invalidation.
  prepare_one(cache, 1, 0x4000000ull, 4000u, 1, 0);
  assert(hooks.install_block(hooks.opaque, 0x4000000ull, bytes, 4, 16, 0, &h,
                             &slot, &fn, &cnt, &pers) ==
         WafexPersistentBlockReady);
  assert(pers == 1u && cache->active == 1u);
  st.cur_as_id = 2;
  st.queued[0].kind = WafexExtCacheInvAsSwitch;
  st.queued[0].as_id = 2;
  st.queued_count = 1;
  assert(hooks.sync_invalidation(hooks.opaque, &epoch, &flags) == 1);
  assert(cache->active == 0u && st.live_count == 0u);

  // 8. release_all leaves active == 0.
  prepare_one(cache, 2, 0x5000000ull, 5000u, 1, 0);
  assert(hooks.install_block(hooks.opaque, 0x5000000ull, bytes, 4, 16, 0, &h,
                             &slot, &fn, &cnt, &pers) ==
         WafexPersistentBlockReady);
  assert(cache->active == 1u);
  assert(hooks.release_all(hooks.opaque) == 1);
  assert(cache->active == 0u && cache->stats.active == 0u);
  assert(st.live_count == 0u);
  assert(st.bump_before_release_ok == 1u);

  // A coarse generation advance revokes all execution rights. An opt-in
  // singleton may reclaim its handle only after a complete fresh snapshot.
  cache->recheck_batch = 1u;
  const uint64_t pc = 0x6000000ull;
  const uint64_t gen = st.cur_code_gen;
  prepare_one(cache, 2, pc, 6000u, gen, 0);
  assert(WafexExtCacheRecordPreparedSourceExact(cache, pc, bytes, 4, 2));
  assert(hooks.install_block(hooks.opaque, pc, bytes, 4, 16, 0, &h, &slot,
                             &fn, &cnt, &pers) == WafexPersistentBlockReady);
  const uint64_t old_handle = h;
  st.cur_code_gen += 12;
  st.queued[0] = (struct WafexExtCacheInvEvent){
      .kind = WafexExtCacheInvKernelWrite, .seq = st.cur_code_gen,
      .as_id = 2, .va_end = UINT64_MAX};
  st.queued_count = 1;
  assert(hooks.sync_invalidation(hooks.opaque, &epoch, &flags) == 1);
  assert(cache->active == 1 && cache->detached_batches == 1);
  prepare_one(cache, 2, pc, 6000u, st.cur_code_gen, 0);
  assert(hooks.lookup_block(hooks.opaque, pc, 16, &h, &slot, &fn, &cnt, &wr)
         == WafexPersistentBlockMiss);
  const unsigned char changed[4] = {0x00, 0x61, 0x73, 0x90};
  for (unsigned trial = 0; trial < 4; ++trial) {
    prepare_one(cache, 2, pc, 6000u + (trial == 1), st.cur_code_gen, trial == 2);
    assert(WafexExtCacheLookupBlockWithSnapshot(cache, pc, 16,
        trial == 0 ? changed : bytes, trial == 3 ? 2 : 4, &h, &slot, &fn, &cnt, &wr)
        == WafexPersistentBlockMiss);
    assert(cache->rechecked_slots == 0);
  }
  prepare_one(cache, 2, pc, 6000u, st.cur_code_gen, 0);
  assert(WafexExtCacheLookupBlockWithSnapshot(cache, pc, 16, bytes, 4,
      &h, &slot, &fn, &cnt, &wr) == WafexPersistentBlockReady);
  assert(cache->rechecked_slots == 1 && h == old_handle && st.live_count == 1);
  // A single drain may also contain targeted kernel writes. Unrelated
  // immutable code remains detached and must still pass the full-byte check.
  st.queued[0].seq = ++st.cur_code_gen;
  st.queued[1] = (struct WafexExtCacheInvEvent){
      .kind = WafexExtCacheInvKernelWrite, .seq = st.cur_code_gen + 1,
      .as_id = 2, .phys_pfn = 6001u};
  st.queued_count = 2;
  assert(hooks.sync_invalidation(hooks.opaque, &epoch, &flags) == 1);
  assert(cache->active == 1 && cache->detached_batches == 2);
  prepare_one(cache, 2, pc, 6000u, st.cur_code_gen, 0);
  assert(WafexExtCacheLookupBlockWithSnapshot(cache, pc, 16, changed, 4,
      &h, &slot, &fn, &cnt, &wr) == WafexPersistentBlockMiss);
  prepare_one(cache, 2, pc, 6000u, st.cur_code_gen, 0);
  assert(WafexExtCacheLookupBlockWithSnapshot(cache, pc, 16, bytes, 4,
      &h, &slot, &fn, &cnt, &wr) == WafexPersistentBlockReady);
  assert(h == old_handle && cache->rechecked_slots == 2);

  // A physical write from an unrelated mapping must still find our slot.
  st.cur_code_gen += 3;
  st.queued[0] = (struct WafexExtCacheInvEvent){
      .kind = WafexExtCacheInvKernelWrite, .seq = st.cur_code_gen - 1,
      .as_id = 99, .phys_pfn = 5999u, .va_start = 5999ULL * 4096,
      .va_end = 6001ULL * 4096};
  st.queued[1] = (struct WafexExtCacheInvEvent){
      .kind = WafexExtCacheInvKernelWrite, .seq = st.cur_code_gen,
      .as_id = 2, .va_end = UINT64_MAX};
  st.queued_count = 2;
  assert(hooks.sync_invalidation(hooks.opaque, &epoch, &flags) == 1);
  assert(cache->active == 0 && st.live_count == 0 && cache->detached_batches == 3);
  prepare_one(cache, 2, pc, 6000u, st.cur_code_gen, 0);
  assert(WafexExtCacheRecordPreparedSourceExact(cache, pc, bytes, 4, 2));
  assert(hooks.install_block(hooks.opaque, pc, bytes, 4, 16, 0, &h, &slot,
                             &fn, &cnt, &pers) == WafexPersistentBlockReady);
  st.queued_count = 1;
  st.queued[0] = st.queued[1];
  st.queued[0].seq = ++st.cur_code_gen;
  st.queued_overflow = 1;
  assert(hooks.sync_invalidation(hooks.opaque, &epoch, &flags) == 1);
  assert(cache->active == 0 && st.live_count == 0);
  assert(cache->detached_batches == 3);
  printf("RECHECK_BATCH_PASS\n");
#if WAFEX_EXT_CACHE_FRAME_PFN
  test_frame_reuse(cache);
#endif
  free(cache);
  printf("FREESTANDING_CODECACHE_UNIT_PASS\n");
  return 0;
}
