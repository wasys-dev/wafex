// SPDX-License-Identifier: MIT
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ExternalCodeCacheFreestanding.h"
#include "ExternalCodeCacheAdapter.h"

struct MockGlueState {
  uint64_t next_handle;
  uint64_t next_slot;
  uint64_t live_count;
  uint64_t install_calls;
  uint64_t last_install_checksum;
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

struct AdapterMockState {
  uint64_t next_handle;
  uint64_t next_slot;
  uint64_t live_count;
  uint64_t asid;
  uint64_t mode;
  uint64_t code_gen;
  uint64_t content_gen;
  uint32_t compile_calls;
  uint8_t last_compiled_byte;
};

static uint64_t adapter_test_block(uint64_t frame) {
  return frame;
}

static int adapter_test_poll(void *user_data,
                             struct WafexExtCacheInvEvent *out_events,
                             uint32_t max_events, uint32_t *out_count,
                             int *out_overflowed, uint64_t *out_as_id,
                             uint64_t *out_code_gen,
                             uint32_t *out_need_flush) {
  struct AdapterMockState *st = (struct AdapterMockState *)user_data;
  (void)out_events;
  (void)max_events;
  *out_count = 0u;
  *out_overflowed = 0;
  *out_as_id = st->asid;
  *out_code_gen = st->code_gen;
  *out_need_flush = 0u;
  return WAFEX_EXT_CACHE_ADAPTER_Z1_SLOT_OK;
}

static int adapter_test_install(void *user_data, const void *bytes,
                                uint64_t length, uint64_t *out_handle,
                                WafexSnapshotBlock *out_fn,
                                uint64_t *out_slot) {
  struct AdapterMockState *st = (struct AdapterMockState *)user_data;
  if (bytes == 0 || length == 0u) return WAFEX_EXT_CACHE_ADAPTER_Z1_SLOT_FULL;
  *out_handle = ++st->next_handle;
  *out_slot = ++st->next_slot;
  *out_fn = adapter_test_block;
  ++st->live_count;
  return WAFEX_EXT_CACHE_ADAPTER_Z1_SLOT_OK;
}

static int adapter_test_resolve(void *user_data, uint64_t handle,
                                WafexSnapshotBlock *out_fn) {
  (void)user_data;
  if (handle == 0u || out_fn == 0) return WAFEX_EXT_CACHE_ADAPTER_Z1_SLOT_FULL;
  *out_fn = adapter_test_block;
  return WAFEX_EXT_CACHE_ADAPTER_Z1_SLOT_OK;
}

static int adapter_test_release_batch(void *user_data, const uint64_t *handles,
                                      uint32_t count, uint32_t *out_released) {
  struct AdapterMockState *st = (struct AdapterMockState *)user_data;
  (void)handles;
  if (st->live_count >= count) st->live_count -= count;
  else st->live_count = 0u;
  *out_released = count;
  return WAFEX_EXT_CACHE_ADAPTER_Z1_SLOT_OK;
}

static int adapter_test_release_all(void *user_data) {
  struct AdapterMockState *st = (struct AdapterMockState *)user_data;
  st->live_count = 0u;
  return WAFEX_EXT_CACHE_ADAPTER_Z1_SLOT_OK;
}

static void adapter_test_void(void *user_data) { (void)user_data; }

static int adapter_test_describe(void *user_data, uint64_t pc,
                                 unsigned source_length,
                                 WafexExternalMMBlockMetadataV1 *out) {
  struct AdapterMockState *st = (struct AdapterMockState *)user_data;
  if (source_length == 0u || out == 0) return 0;
  memset(out, 0, sizeof(*out));
  out->struct_size = sizeof(*out);
  out->abi_version = WAFEX_EXTERNALMM_MTRACK_ABI_V1;
  out->asid = st->asid;
  out->mode = st->mode != 0u ? st->mode : 3u;
  out->global_code_gen = st->code_gen;
  out->page_count = 1u;
  out->effective_writable = 1u;
  out->pages[0].asid = st->asid;
  out->pages[0].va_page = pc & ~4095ull;
  out->pages[0].phys_pfn = 7200u;
  out->pages[0].mapping_gen = 30u;
  out->pages[0].content_gen = st->content_gen;
  out->pages[0].flags = WAFEX_MTRACK_PAGE_CODE_GUARD;
  return 1;
}

static int adapter_test_compile(void *user_data, uint64_t pc,
                                const unsigned char *x86_bytes,
                                unsigned x86_length, unsigned *out_decoded,
                                unsigned char *wasm_bytes,
                                unsigned wasm_capacity,
                                unsigned instruction_limit) {
  struct AdapterMockState *st = (struct AdapterMockState *)user_data;
  (void)pc;
  if (x86_length == 0u || wasm_capacity < 8u || instruction_limit == 0u ||
      x86_bytes == 0 || out_decoded == 0 || wasm_bytes == 0) return 0;
  ++st->compile_calls;
  st->last_compiled_byte = x86_bytes[1];
  static const unsigned char wasm[8] = {0u, 0x61u, 0x73u, 0x6du, 1u, 0u, 0u, 0u};
  memcpy(wasm_bytes, wasm, sizeof(wasm));
  *out_decoded = 1u;
  return (int)sizeof(wasm);
}

static int adapter_test_describe_legacy(
    void *user_data, uint64_t pc, unsigned source_length,
    struct WafexExternalCodeCacheBlockMetadata *out) {
  struct AdapterMockState *st = (struct AdapterMockState *)user_data;
  if (source_length == 0u || out == 0) return 0;
  memset(out, 0, sizeof(*out));
  out->as_id = st->asid;
  out->mode = st->mode != 0u ? st->mode : 3u;
  out->global_code_gen = st->code_gen;
  out->page_count = 1u;
  out->pages[0].guest_page_base = pc & ~4095ull;
  out->pages[0].phys_pfn = 7200u;
  out->pages[0].page_generation = 7u;
  return 1;
}

static int adapter_test_mark(void *user_data, uint64_t asid,
                             const WafexExternalMMPageDescV1 *pages,
                             uint32_t page_count) {
  (void)user_data;
  if (asid == 0u || pages == 0 || page_count == 0u ||
      page_count > WAFEX_MTRACK_MAX_PAGES) return 0;
  for (uint32_t i = 0u; i < page_count; ++i) {
    if (pages[i].asid != asid ||
        (pages[i].flags & WAFEX_MTRACK_PAGE_CODE_GUARD) == 0u ||
        (pages[i].flags & (WAFEX_MTRACK_PAGE_WRITE_PENDING |
                           WAFEX_MTRACK_PAGE_TRANSIENT)) != 0u) return 0;
  }
  return 1;
}

static void test_stage2_adapter_links(struct WafexExtCache *cache) {
  struct AdapterMockState st = {
      .next_handle = 100u,
      .next_slot = 200u,
      .live_count = 0u,
      .asid = 1u,
      .mode = 3u,
      .code_gen = 1u,
      .content_gen = 7u,
  };
  struct WafexExternalCodeCacheAdapter adapter;
  const struct WafexExternalCodeCacheZ1Bindings z1 = {
      .user_data = &st,
      .poll_invalidation = adapter_test_poll,
      .install_module = adapter_test_install,
      .resolve_handle = adapter_test_resolve,
      .release_batch = adapter_test_release_batch,
      .release_all = adapter_test_release_all,
      .flush_data_cache = adapter_test_void,
      .bump_tail_cache_epoch = adapter_test_void,
      .poll_user_data = &st,
  };
  static unsigned char guest_code[2][4] = {
      {0x90u, 0x90u, 0x90u, 0xc3u},
      {0x90u, 0x91u, 0x90u, 0xc3u},
  };
  uint64_t handles[2] = {0u, 0u};
  uint64_t slots[2] = {0u, 0u};
  uint32_t persistent = 0u;
  unsigned count = 0u;
  WafexSnapshotBlock fn = 0;
  assert(WafexExternalCodeCacheAdapterInit(
      &adapter, cache, adapter_test_compile, &st,
      adapter_test_describe_legacy, &st, &z1) == 1);
  assert(WafexExternalCodeCacheAdapterSetPersistentReuse(&adapter, 1u) == 1);
  assert(WafexExternalCodeCacheAdapterSetMTrackV1(
      &adapter, 1u, adapter_test_describe, &st, adapter_test_mark, &st) == 1);
  assert(WafexExternalCodeCacheAdapterSetDirectChaining(&adapter, 1u) == 1);
  for (uint32_t i = 0u; i < 2u; ++i) {
    const uint64_t pc = 0x630100ull + (uint64_t)i * 0x100ull;
    unsigned char wasm[8];
    unsigned decoded = 0u;
    int wasm_length;
    assert(WafexExternalCodeCacheAdapterPrepareBlockV1(
        &adapter, pc, sizeof(guest_code[i]), 1u, 0u) == 1);
    wasm_length = WafexExternalCodeCacheAdapterCompileSnapshot(
        &adapter, pc, guest_code[i], sizeof(guest_code[i]), &decoded,
        wasm, sizeof(wasm), 1u);
    assert(wasm_length == (int)sizeof(wasm) && decoded == 1u);
    assert(WafexExtCacheRecordPreparedSourceExact(
        cache, pc, guest_code[i], sizeof(guest_code[i]),
        sizeof(guest_code[i])) == 1);
    assert(WafexExternalCodeCacheAdapterInstallBlock(
        &adapter, pc, wasm, (unsigned)wasm_length, 1u, 0u,
        &handles[i], &slots[i], &fn, &count,
        &persistent) == WafexPersistentBlockReady);
    assert(persistent == 1u && count == 1u && handles[i] != 0u && slots[i] != 0u);
  }
  assert(st.compile_calls == 2u);
  uint32_t tail_slot = 0u;
  assert(WafexExternalCodeCacheAdapterRegisterDirectLink(
      &adapter, handles[0], slots[0], 0u, handles[1], slots[1],
      &tail_slot) == 0);
  assert(tail_slot == 0u);
  assert(WafexExternalCodeCacheAdapterSetMTrackStage2(&adapter, 1u) == 1);
  const uint32_t resolved_slot = WafexExternalCodeCacheAdapterResolveTailTarget(
      &adapter, handles[0], slots[0], 0u, 0x630200ull, &tail_slot);
  assert(resolved_slot == slots[1] && tail_slot == (uint32_t)slots[1]);
  uint32_t direct_slot = 0u;
  assert(WafexExternalCodeCacheAdapterRegisterDirectLink(
      &adapter, handles[0], slots[0], 1u, handles[1], slots[1],
      &direct_slot) == 1);
  assert(direct_slot == (uint32_t)slots[1]);
  assert(WafexExternalCodeCacheAdapterActiveLinks(&adapter) == 2u);
  assert(WafexExtCacheInvalidatePhysRange(cache, 7200u, 7201u) == 2u);
  assert(tail_slot == 0u && direct_slot == 0u &&
         WafexExternalCodeCacheAdapterActiveLinks(&adapter) == 0u &&
         cache->active == 0u && st.live_count == 0u);

  // A content-generation change after the external write must compile the new
  // bytes, then serve the next entry from the guarded cache without compiling
  // or installing another module.
  guest_code[1][1] = 0x92u;
  ++st.content_gen;
  const uint64_t target_pc = 0x630200ull;
  uint64_t reinstalled_handle = 0u;
  uint64_t reinstalled_slot = 0u;
  unsigned char recompiled_wasm[8];
  unsigned recompiled_decoded = 0u;
  int recompiled_length;
  assert(WafexExternalCodeCacheAdapterPrepareBlockV1(
      &adapter, target_pc, sizeof(guest_code[1]), 1u, 0u) == 1);
  assert(st.compile_calls == 2u);
  recompiled_length = WafexExternalCodeCacheAdapterCompileSnapshot(
      &adapter, target_pc, guest_code[1], sizeof(guest_code[1]),
      &recompiled_decoded, recompiled_wasm, sizeof(recompiled_wasm), 1u);
  assert(recompiled_length == (int)sizeof(recompiled_wasm) &&
         recompiled_decoded == 1u && st.compile_calls == 3u);
  assert(WafexExtCacheRecordPreparedSourceExact(
      cache, target_pc, guest_code[1], sizeof(guest_code[1]),
      sizeof(guest_code[1])) == 1);
  assert(WafexExternalCodeCacheAdapterInstallBlock(
      &adapter, target_pc, recompiled_wasm, (unsigned)recompiled_length, 1u, 0u,
      &reinstalled_handle, &reinstalled_slot, &fn, &count,
      &persistent) == WafexPersistentBlockReady);
  assert(persistent == 1u && count == 1u && st.compile_calls == 3u &&
         st.last_compiled_byte == 0x92u && cache->active == 1u &&
         st.live_count == 1u);
  assert(WafexExternalCodeCacheAdapterPrepareBlockV1(
      &adapter, target_pc, sizeof(guest_code[1]), 0u, 0u) == 1);
  uint64_t lookup_handle = 0u;
  uint64_t lookup_slot = 0u;
  WafexSnapshotBlock lookup_fn = 0;
  unsigned lookup_count = 0u;
  unsigned lookup_writable = 0u;
  assert(WafexExternalCodeCacheAdapterLookupBlock(
      &adapter, target_pc, 1u, &lookup_handle, &lookup_slot, &lookup_fn,
      &lookup_count, &lookup_writable) == WafexPersistentBlockReady);
  assert(lookup_handle == reinstalled_handle && lookup_slot == reinstalled_slot &&
         lookup_count == 1u && lookup_writable == 0u &&
         st.compile_calls == 3u && st.live_count == 1u);
  assert(WafexExternalCodeCacheAdapterReleaseAll(&adapter) == 1);
  assert(cache->active == 0u && st.live_count == 0u);
  fprintf(stderr,
          "MTRACK_STAGE2_ADAPTER_CHAIN=PASS stage1_rejected=1 tail_resolved=1 direct_registered=1 invalidated_edges=2 changed_source_compile=1 reentry_hit=1 active=0\n");
}

static void test_stage3_rwx_cache_reuse(struct WafexExtCache *cache) {
  for (uint32_t width = 32u; width <= 64u; width += 32u) {
    struct AdapterMockState st = {
        .next_handle = 300u,
        .next_slot = 400u,
        .live_count = 0u,
        .asid = 1u,
        .mode = width,
        .code_gen = 1u,
        .content_gen = 9u,
    };
    struct WafexExternalCodeCacheAdapter adapter;
    const struct WafexExternalCodeCacheZ1Bindings z1 = {
        .user_data = &st,
        .poll_invalidation = adapter_test_poll,
        .install_module = adapter_test_install,
        .resolve_handle = adapter_test_resolve,
        .release_batch = adapter_test_release_batch,
        .release_all = adapter_test_release_all,
        .flush_data_cache = adapter_test_void,
        .bump_tail_cache_epoch = adapter_test_void,
        .poll_user_data = &st,
    };
    const uint64_t pc = 0x740000ull + (uint64_t)width * 0x1000ull;
    unsigned char guest_code[4] = {0x90u, 0x90u, 0x90u, 0xc3u};
    unsigned char patched_code[4] = {0x90u, 0x92u, 0x90u, 0xc3u};
    unsigned char wasm[8];
    unsigned decoded = 0u;
    unsigned count = 0u;
    uint32_t persistent = 0u;
    uint64_t handle = 0u, slot = 0u;
    WafexSnapshotBlock fn = 0;
    assert(WafexExternalCodeCacheAdapterInit(
        &adapter, cache, adapter_test_compile, &st,
        adapter_test_describe_legacy, &st, &z1) == 1);
    assert(WafexExternalCodeCacheAdapterSetPersistentReuse(&adapter, 1u) == 1);
    assert(WafexExternalCodeCacheAdapterSetMTrackV1(
        &adapter, 1u, adapter_test_describe, &st, adapter_test_mark, &st) == 1);
    assert(WafexExternalCodeCacheAdapterSetMTrackInvalidationDiagnosticsV1(
        &adapter, 1u) == 1);

    assert(WafexExternalCodeCacheAdapterPrepareBlockV1(
        &adapter, pc, sizeof(guest_code), 1u, 0u) == 1);
    int wasm_length = WafexExternalCodeCacheAdapterCompileSnapshot(
        &adapter, pc, guest_code, sizeof(guest_code), &decoded, wasm,
        sizeof(wasm), 1u);
    assert(wasm_length == (int)sizeof(wasm) && decoded == 1u &&
           st.compile_calls == 1u);
    assert(WafexExtCacheRecordPreparedSourceExact(
        cache, pc, guest_code, sizeof(guest_code), sizeof(guest_code)) == 1);
    assert(WafexExternalCodeCacheAdapterInstallBlock(
        &adapter, pc, wasm, (unsigned)wasm_length, 1u, 0u, &handle, &slot,
        &fn, &count, &persistent) == WafexPersistentBlockReady);
    assert(persistent == 1u && count == 1u);
    for (uint32_t i = 0u; i < 200u; ++i) {
      uint64_t hit_handle = 0u, hit_slot = 0u;
      WafexSnapshotBlock hit_fn = 0;
      unsigned hit_count = 0u, hit_writable = 0u;
      assert(WafexExternalCodeCacheAdapterPrepareBlockV1(
          &adapter, pc, sizeof(guest_code), 0u, 0u) == 1);
      assert(WafexExternalCodeCacheAdapterLookupBlock(
          &adapter, pc, 1u, &hit_handle, &hit_slot, &hit_fn, &hit_count,
          &hit_writable) == WafexPersistentBlockReady);
      assert(hit_handle == handle && hit_slot == slot && hit_count == 1u &&
             hit_writable == 0u);
    }
    assert(st.compile_calls == 1u && cache->active == 1u);

    assert(WafexExtCacheAdapterInvalidatePhysRangeReasonV1(
        &adapter, 7200u, 7201u,
        WAFEX_MTRACK_INVALIDATION_GUARDED_WRITE) == 1u);
    st.content_gen += 1u;
    decoded = 0u;
    assert(WafexExternalCodeCacheAdapterPrepareBlockV1(
        &adapter, pc, sizeof(patched_code), 1u, 0u) == 1);
    wasm_length = WafexExternalCodeCacheAdapterCompileSnapshot(
        &adapter, pc, patched_code, sizeof(patched_code), &decoded, wasm,
        sizeof(wasm), 1u);
    assert(wasm_length == (int)sizeof(wasm) && decoded == 1u &&
           st.compile_calls == 2u);
    assert(WafexExtCacheRecordPreparedSourceExact(
        cache, pc, patched_code, sizeof(patched_code), sizeof(patched_code)) ==
           1);
    assert(WafexExternalCodeCacheAdapterInstallBlock(
        &adapter, pc, wasm, (unsigned)wasm_length, 1u, 0u, &handle, &slot,
        &fn, &count, &persistent) == WafexPersistentBlockReady);
    assert(persistent == 1u && count == 1u);
    for (uint32_t i = 0u; i < 200u; ++i) {
      uint64_t hit_handle = 0u, hit_slot = 0u;
      WafexSnapshotBlock hit_fn = 0;
      unsigned hit_count = 0u, hit_writable = 0u;
      assert(WafexExternalCodeCacheAdapterPrepareBlockV1(
          &adapter, pc, sizeof(patched_code), 0u, 0u) == 1);
      assert(WafexExternalCodeCacheAdapterLookupBlock(
          &adapter, pc, 1u, &hit_handle, &hit_slot, &hit_fn, &hit_count,
          &hit_writable) == WafexPersistentBlockReady);
      assert(hit_handle == handle && hit_slot == slot && hit_count == 1u &&
             hit_writable == 0u);
    }
    assert(st.compile_calls == 2u && cache->active == 1u && st.live_count == 1u);
    assert(WafexExternalCodeCacheAdapterReleaseAll(&adapter) == 1);
    assert(cache->active == 0u && st.live_count == 0u);
  }
  fprintf(stderr,
          "MTRACK_STAGE3_RWX_CACHE_REUSE=PASS widths=w32,w64 initial_compile=1 patch_compile=1 lookups=200+200 active=0\n");
}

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
  uint64_t checksum = UINT64_C(1469598103934665603);
  for (uint32_t i = 0; i < len; ++i) {
    checksum = (checksum ^ bytes[i]) * UINT64_C(1099511628211);
  }
  st->install_calls += 1u;
  st->last_install_checksum = checksum;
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
  uint64_t s = installed_table_slot;
  *out_table_slot = s;
  *out_fn = (WafexSnapshotBlock)(uintptr_t)(0x100000ull + s);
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

  // 2. Opt-in MTrack-v1 publication and exact generation match on re-entry.
  fprintf(stderr, "MTrack cache test: enable\n");
  WafexExtCacheSetMTrackEnabled(cache, 1u);
  WafexExternalMMBlockMetadataV1 mtrack;
  memset(&mtrack, 0, sizeof(mtrack));
  mtrack.struct_size = sizeof(mtrack);
  mtrack.abi_version = WAFEX_EXTERNALMM_MTRACK_ABI_V1;
  mtrack.page_count = 1u;
  mtrack.effective_writable = 1u;
  mtrack.asid = 1u;
  mtrack.mode = 3u;
  mtrack.global_code_gen = 2u;
  mtrack.pages[0].asid = 1u;
  mtrack.pages[0].va_page = 0x600000ull;
  mtrack.pages[0].phys_pfn = 7000u;
  mtrack.pages[0].mapping_gen = 9u;
  mtrack.pages[0].content_gen = 4u;
  mtrack.pages[0].flags = WAFEX_MTRACK_PAGE_CODE_GUARD;
  assert(WafexExtCachePrepareBlockMTrackV1(cache, &mtrack, 0x600000ull,
                                           1u) == 1);
  fprintf(stderr, "MTrack cache test: single-page prepared\n");
  assert(hooks.install_block(hooks.opaque, 0x600000ull, bytes, sizeof(bytes),
                             1u, 0u, &h, &slot, &fn, &cnt, &pers) ==
         WafexPersistentBlockReady);
  assert(pers == 1u && cnt == 1u && cache->active == 1u);
  assert(cache->mtrack_entries[cache->sparse_slots[0]].valid == 1u);
  fprintf(stderr, "MTrack cache test: single-page installed\n");
  assert(cache->stats.mtrack_reusable_installs == 1u);
  int prepared_hit = WafexExtCachePrepareBlockMTrackV1(
      cache, &mtrack, 0x600000ull, 0u);
  fprintf(stderr, "MTrack cache test: lookup metadata prepared=%d\n",
          prepared_hit);
  int lookup_hit = hooks.lookup_block(
      hooks.opaque, 0x600000ull, 1u, &h, &slot, &fn, &cnt, &wr);
  fprintf(stderr, "MTrack cache test: lookup returned=%d active=%u\n",
          lookup_hit, cache->active);
  assert(prepared_hit == 1);
  assert(lookup_hit == WafexPersistentBlockReady);
  fprintf(stderr, "MTrack cache test: single-page hit\n");
  assert(cnt == 1u && wr == 0u && cache->stats.mtrack_reusable_hits == 1u);
  mtrack.pages[0].content_gen += 1u;
  assert(WafexExtCachePrepareBlockMTrackV1(cache, &mtrack, 0x600000ull,
                                           1u) == 1);
  assert(hooks.lookup_block(hooks.opaque, 0x600000ull, 1u, &h, &slot, &fn,
                            &cnt, &wr) == WafexPersistentBlockMiss);
  assert(cache->active == 0u && st.live_count == 0u);
  fprintf(stderr, "MTrack cache test: single-page generation miss\n");

  // A two-page guarded block must revalidate both backing generations.
  mtrack.page_count = 2u;
  mtrack.pages[1].asid = 1u;
  mtrack.pages[1].va_page = 0x601000ull;
  mtrack.pages[1].phys_pfn = 7001u;
  mtrack.pages[1].mapping_gen = 10u;
  mtrack.pages[1].content_gen = 5u;
  mtrack.pages[1].flags = WAFEX_MTRACK_PAGE_CODE_GUARD;
  assert(WafexExtCachePrepareBlockMTrackV1(cache, &mtrack, 0x600000ull,
                                           1u) == 1);
  fprintf(stderr, "MTrack cache test: two-page prepared\n");
  assert(hooks.install_block(hooks.opaque, 0x600000ull, bytes, sizeof(bytes),
                             1u, 0u, &h, &slot, &fn, &cnt, &pers) ==
         WafexPersistentBlockReady);
  fprintf(stderr, "MTrack cache test: two-page installed\n");
  assert(pers == 1u && cache->active == 1u);
  assert(WafexExtCachePrepareBlockMTrackV1(cache, &mtrack, 0x600000ull,
                                           0u) == 1);
  assert(hooks.lookup_block(hooks.opaque, 0x600000ull, 1u, &h, &slot, &fn,
                            &cnt, &wr) == WafexPersistentBlockReady);
  fprintf(stderr, "MTrack cache test: two-page hit\n");
  mtrack.pages[1].content_gen += 1u;
  assert(WafexExtCachePrepareBlockMTrackV1(cache, &mtrack, 0x600000ull,
                                           1u) == 1);
  assert(hooks.lookup_block(hooks.opaque, 0x600000ull, 1u, &h, &slot, &fn,
                            &cnt, &wr) == WafexPersistentBlockMiss);
  assert(cache->active == 0u && st.live_count == 0u);
  fprintf(stderr, "MTrack cache test: two-page generation miss\n");

  // WRITE_PENDING, transient writable pages, and data-cache flush requests
  // must never become reusable entries.
  mtrack.page_count = 1u;
  mtrack.effective_writable = 1u;
  mtrack.need_data_cache_flush = 0u;
  mtrack.pages[0].va_page = 0x600000ull;
  mtrack.pages[0].phys_pfn = 7000u;
  mtrack.pages[0].mapping_gen = 9u;
  mtrack.pages[0].content_gen = 4u;
  mtrack.pages[0].flags = WAFEX_MTRACK_PAGE_CODE_GUARD |
                          WAFEX_MTRACK_PAGE_WRITE_PENDING;
  assert(WafexExtCachePrepareBlockMTrackV1(cache, &mtrack, 0x600000ull,
                                           1u) == 0);
  mtrack.pages[0].flags = WAFEX_MTRACK_PAGE_TRANSIENT;
  assert(WafexExtCachePrepareBlockMTrackV1(cache, &mtrack, 0x600000ull,
                                           1u) == 0);
  mtrack.pages[0].flags = WAFEX_MTRACK_PAGE_CODE_GUARD;
  mtrack.need_data_cache_flush = 1u;
  assert(WafexExtCachePrepareBlockMTrackV1(cache, &mtrack, 0x600000ull,
                                           1u) == 0);
  assert(cache->active == 0u && st.live_count == 0u);

  // Mapping-generation changes retire the old slot even with content_gen
  // unchanged (remap/COW/mprotect identity changes).
  mtrack.need_data_cache_flush = 0u;
  assert(WafexExtCachePrepareBlockMTrackV1(cache, &mtrack, 0x600000ull,
                                           1u) == 1);
  assert(hooks.install_block(hooks.opaque, 0x600000ull, bytes, sizeof(bytes),
                             1u, 0u, &h, &slot, &fn, &cnt, &pers) ==
         WafexPersistentBlockReady);
  mtrack.pages[0].mapping_gen += 1u;
  assert(WafexExtCachePrepareBlockMTrackV1(cache, &mtrack, 0x600000ull,
                                           1u) == 1);
  assert(hooks.lookup_block(hooks.opaque, 0x600000ull, 1u, &h, &slot, &fn,
                            &cnt, &wr) == WafexPersistentBlockMiss);
  assert(cache->active == 0u && st.live_count == 0u);

  // PFN invalidation must retire two virtual aliases of the same guarded
  // backing page and leave no installed handles active.
  mtrack.pages[0].mapping_gen = 20u;
  mtrack.pages[0].va_page = 0x610000ull;
  mtrack.pages[0].phys_pfn = 7100u;
  assert(WafexExtCachePrepareBlockMTrackV1(cache, &mtrack, 0x610000ull,
                                           1u) == 1);
  assert(hooks.install_block(hooks.opaque, 0x610000ull, bytes, sizeof(bytes),
                             1u, 0u, &h, &slot, &fn, &cnt, &pers) ==
         WafexPersistentBlockReady);
  mtrack.pages[0].va_page = 0x620000ull;
  mtrack.pages[0].mapping_gen = 21u;
  assert(WafexExtCachePrepareBlockMTrackV1(cache, &mtrack, 0x620000ull,
                                           1u) == 1);
  assert(hooks.install_block(hooks.opaque, 0x620000ull, bytes, sizeof(bytes),
                             1u, 0u, &h, &slot, &fn, &cnt, &pers) ==
         WafexPersistentBlockReady);
  assert(cache->active == 2u && st.live_count == 2u);
  assert(WafexExtCacheInvalidatePhysRange(cache, 7100u, 7101u) == 2u);
  assert(cache->active == 0u && st.live_count == 0u);
  fprintf(stderr, "MTrack cache test: aliases retired by PFN\n");

  // Re-entry at the same PC after a guarded write invalidation must install
  // the new bytes, then a second PFN invalidation must release that slot too.
  const uint64_t old_checksum = st.last_install_checksum;
  const uint64_t installs_before_reentry = st.install_calls;
  const unsigned char rewritten_bytes[4] = {0x00, 0x61, 0x73, 0x6e};
  mtrack.pages[0].va_page = 0x610000ull;
  mtrack.pages[0].mapping_gen = 20u;
  mtrack.pages[0].content_gen += 1u;
  assert(WafexExtCachePrepareBlockMTrackV1(cache, &mtrack, 0x610000ull,
                                           1u) == 1);
  assert(hooks.install_block(hooks.opaque, 0x610000ull, rewritten_bytes,
                             sizeof(rewritten_bytes), 1u, 0u, &h, &slot, &fn,
                             &cnt, &pers) == WafexPersistentBlockReady);
  assert(st.install_calls == installs_before_reentry + 1u);
  assert(pers == 1u && cache->active == 1u && st.live_count == 1u);
  assert(st.last_install_checksum != old_checksum);
  fprintf(stderr,
          "MTRACK_WRITE_INVALIDATE_REINSTALL=PASS pc=0x610000 bytes=changed active=1\n");
  assert(WafexExtCacheInvalidatePhysRange(cache, 7100u, 7101u) == 1u);
  assert(cache->active == 0u && st.live_count == 0u);
  fprintf(stderr, "MTRACK_WRITE_INVALIDATE_RELEASE=PASS active=0 released=balanced\n");

#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
  // Retiring a guarded cross-page target must clear inbound slots while
  // preserving the source and an unrelated guarded page/link.
  const uint32_t stage3_modes[] = {32u, 64u};
  for (uint32_t stage3_mode_index = 0u; stage3_mode_index < 2u;
       ++stage3_mode_index) {
  st.mode = stage3_modes[stage3_mode_index];
  memset(&mtrack, 0, sizeof(mtrack));
  mtrack.struct_size = sizeof(mtrack);
  mtrack.abi_version = WAFEX_EXTERNALMM_MTRACK_ABI_V1;
  mtrack.page_count = 1u;
  mtrack.effective_writable = 1u;
  mtrack.asid = 1u;
  mtrack.mode = stage3_modes[stage3_mode_index];
  mtrack.global_code_gen = 2u;
  mtrack.pages[0].asid = 1u;
  mtrack.pages[0].phys_pfn = 7200u;
  mtrack.pages[0].mapping_gen = 30u;
  mtrack.pages[0].content_gen = 7u;
  mtrack.pages[0].flags = WAFEX_MTRACK_PAGE_CODE_GUARD;
  mtrack.pages[0].va_page = 0x630000ull;
  assert(WafexExtCachePrepareBlockMTrackV1(cache, &mtrack, 0x630000ull,
                                           1u) == 1);
  uint64_t from_handle = 0u, from_slot = 0u;
  assert(hooks.install_block(hooks.opaque, 0x630000ull, bytes, sizeof(bytes),
                             1u, 0u, &from_handle, &from_slot, &fn, &cnt,
                             &pers) == WafexPersistentBlockReady);
  assert(pers == 1u);
  mtrack.pages[0].va_page = 0x631000ull;
  mtrack.pages[0].phys_pfn = 7201u;
  mtrack.pages[0].mapping_gen = 31u;
  assert(WafexExtCachePrepareBlockMTrackV1(cache, &mtrack, 0x631000ull,
                                           1u) == 1);
  uint64_t target_handle = 0u, target_slot = 0u;
  assert(hooks.install_block(hooks.opaque, 0x631000ull, bytes, sizeof(bytes),
                             1u, 0u, &target_handle, &target_slot, &fn, &cnt,
                             &pers) == WafexPersistentBlockReady);
  assert(pers == 1u);
  mtrack.pages[0].va_page = 0x632000ull;
  mtrack.pages[0].phys_pfn = 7202u;
  mtrack.pages[0].mapping_gen = 32u;
  uint64_t survivor_handle = 0u, survivor_slot = 0u;
  assert(WafexExtCachePrepareBlockMTrackV1(cache, &mtrack, 0x632000ull,
                                           1u) == 1);
  assert(hooks.install_block(hooks.opaque, 0x632000ull, bytes, sizeof(bytes),
                             1u, 0u, &survivor_handle, &survivor_slot, &fn,
                             &cnt, &pers) == WafexPersistentBlockReady);
  assert(pers == 1u && cache->active == 3u && st.live_count == 3u);
  assert(WafexExtCacheChainSetEnabled(cache, 1u) == 1);
  uint32_t tail_slot = 0u;
  assert(WafexExtCacheChainRegister(cache, from_handle, from_slot, 0u,
                                    target_handle, target_slot,
                                    &tail_slot) == 1);
  assert(tail_slot == (uint32_t)target_slot);
  uint32_t reverse_tail_slot = 0u;
  assert(WafexExtCacheChainRegister(cache, target_handle, target_slot, 1u,
                                    from_handle, from_slot,
                                    &reverse_tail_slot) == 1);
  assert(reverse_tail_slot == (uint32_t)from_slot);
  uint32_t survivor_tail_slot = 0u;
  assert(WafexExtCacheChainRegister(cache, from_handle, from_slot, 2u,
                                    survivor_handle, survivor_slot,
                                    &survivor_tail_slot) == 1);
  assert(survivor_tail_slot == (uint32_t)survivor_slot);
  uint32_t survivor_reverse_slot = 0u;
  assert(WafexExtCacheChainRegister(cache, survivor_handle, survivor_slot, 3u,
                                    from_handle, from_slot,
                                    &survivor_reverse_slot) == 1);
  assert(survivor_reverse_slot == (uint32_t)from_slot);
  assert(WafexExtCacheChainGetActive(cache) == 4u);
  assert(WafexExtCacheSetMTrackInvalidationDiagnosticsV1(cache, 1u) == 1);
  WafexExternalMMInvalidationStatsV1 invalidation_stats = {
      .struct_size = sizeof(WafexExternalMMInvalidationStatsV1),
      .abi_version = WAFEX_MTRACK_INVALIDATION_STATS_ABI_V1,
  };
  const uint64_t target_epoch_before = cache->epoch;
  const uint64_t target_chain_epoch_before = WafexExtCacheChainGetEpoch(cache);
  assert(WafexExtCacheInvalidatePhysRangeReasonV1(
             cache, 7201u, 7202u,
             WAFEX_MTRACK_INVALIDATION_GUARDED_WRITE) == 1u);
  assert(tail_slot == 0u && reverse_tail_slot == 0u &&
         survivor_tail_slot == (uint32_t)survivor_slot &&
         survivor_reverse_slot == (uint32_t)from_slot &&
         WafexExtCacheChainGetActive(cache) == 2u);
  uint64_t stale_target = 0u;
  uint32_t stale_slot = 0u;
  assert(WafexExtCacheChainResolve(cache, from_handle, from_slot, 0u,
                                   &stale_target, &stale_slot, 0) == 0);
  assert(WafexExtCacheChainResolve(cache, from_handle, from_slot, 2u,
                                   &stale_target, &stale_slot, 0) == 1);
  assert(stale_target == survivor_handle && stale_slot == survivor_slot);
  assert(cache->active == 2u && st.live_count == 2u);
  assert(WafexExtCacheChainGetEpoch(cache) > target_chain_epoch_before);
  assert(WafexExtCacheReadMTrackInvalidationStatsV1(cache,
                                                    &invalidation_stats) == 1);
  assert(invalidation_stats.calls_by_reason[
             WAFEX_MTRACK_INVALIDATION_GUARDED_WRITE] == 1u);
  assert(invalidation_stats.blocks_by_reason[
             WAFEX_MTRACK_INVALIDATION_GUARDED_WRITE] == 1u);
  assert(invalidation_stats.inbound_tail_links_severed == 1u);
  const uint64_t tail_epoch_after_code_invalidation =
      invalidation_stats.tail_epoch_bumps;
  assert(cache->epoch > target_epoch_before);
  uint32_t unrelated_tail_hits = 0u;
  for (uint32_t i = 0u; i < 100u; ++i) {
    assert(WafexExtCacheChainResolve(cache, from_handle, from_slot, 2u,
                                     &stale_target, &stale_slot, 0) == 1);
    assert(stale_target == survivor_handle && stale_slot == survivor_slot);
    ++unrelated_tail_hits;
    assert(WafexExtCacheChainResolve(cache, survivor_handle, survivor_slot, 3u,
                                     &stale_target, &stale_slot, 0) == 1);
    assert(stale_target == from_handle && stale_slot == from_slot);
    ++unrelated_tail_hits;
  }
  fprintf(stderr,
          "MTRACK_STAGE3_CROSS_PAGE_TAIL_SEVER=PASS width=w%u target=P2-invalidated source=P1-survived unrelated=P3-survived inbound=1 p1_p3_chain_resolves=%u/200 relink-ready=1 active=2\n",
          stage3_modes[stage3_mode_index], unrelated_tail_hits);

  const uint64_t data_epoch_before = cache->epoch;
  const uint64_t data_chain_epoch_before = WafexExtCacheChainGetEpoch(cache);
  const uint32_t data_links_before = WafexExtCacheChainGetActive(cache);
  for (uint64_t i = 0u; i < 100u; ++i) {
    assert(WafexExtCacheInvalidatePhysRangeReasonV1(
               cache, 9000u + i, 9001u + i,
               WAFEX_MTRACK_INVALIDATION_RANGE) == 0u);
  }
  // This guarded mapping has no installed code block and must take the same
  // O(1) skip path as ordinary writable data pages.
  const WafexExternalMMPageDescV1 unrelated_guarded_p2 = {
      .asid = 1u,
      .va_page = 0x640000ull,
      .phys_pfn = 12000u,
      .mapping_gen = 81u,
      .content_gen = 92u,
      .flags = WAFEX_MTRACK_PAGE_CODE_GUARD,
  };
  assert((unrelated_guarded_p2.flags & WAFEX_MTRACK_PAGE_CODE_GUARD) != 0u);
  for (uint64_t i = 0u; i < 100u; ++i) {
    assert(WafexExtCacheInvalidatePhysRangeReasonV1(
               cache, unrelated_guarded_p2.phys_pfn,
               unrelated_guarded_p2.phys_pfn + 1u,
               WAFEX_MTRACK_INVALIDATION_RANGE) == 0u);
  }
  assert(cache->epoch == data_epoch_before &&
         WafexExtCacheChainGetEpoch(cache) == data_chain_epoch_before &&
         WafexExtCacheChainGetActive(cache) == data_links_before &&
         cache->active == 2u && st.live_count == 2u);
  assert(WafexExtCacheReadMTrackInvalidationStatsV1(cache,
                                                    &invalidation_stats) == 1);
  assert(invalidation_stats.calls_by_reason[WAFEX_MTRACK_INVALIDATION_RANGE] ==
         200u);
  assert(invalidation_stats.blocks_by_reason[WAFEX_MTRACK_INVALIDATION_RANGE] ==
         0u);
  assert(invalidation_stats.skipped_untracked_notifications == 200u);
  assert(invalidation_stats.tail_epoch_bumps == tail_epoch_after_code_invalidation);
  unrelated_tail_hits = 0u;
  for (uint32_t i = 0u; i < 100u; ++i) {
    assert(WafexExtCacheChainResolve(cache, from_handle, from_slot, 2u,
                                     &stale_target, &stale_slot, 0) == 1);
    assert(stale_target == survivor_handle && stale_slot == survivor_slot);
    ++unrelated_tail_hits;
    assert(WafexExtCacheChainResolve(cache, survivor_handle, survivor_slot, 3u,
                                     &stale_target, &stale_slot, 0) == 1);
    assert(stale_target == from_handle && stale_slot == from_slot);
    ++unrelated_tail_hits;
  }
  fprintf(stderr,
          "MTRACK_STAGE3_UNTRACKED_DATA_ZERO_COLLATERAL=PASS width=w%u data_notifications=100 guarded_p2_notifications=100 blocks=0 links=unchanged tail_epoch_delta=0 p1_p3_chain_resolves=%u/200 active=2\n",
          stage3_modes[stage3_mode_index], unrelated_tail_hits);

  const unsigned char patched_target_bytes[4] = {0x90u, 0x92u, 0x90u, 0xc3u};
  mtrack.pages[0].va_page = 0x631000ull;
  mtrack.pages[0].phys_pfn = 7201u;
  mtrack.pages[0].mapping_gen = 31u;
  mtrack.pages[0].content_gen += 1u;
  assert(WafexExtCachePrepareBlockMTrackV1(cache, &mtrack, 0x631000ull,
                                           1u) == 1);
  uint64_t patched_handle = 0u, patched_slot = 0u;
  assert(hooks.install_block(hooks.opaque, 0x631000ull, patched_target_bytes,
                             sizeof(patched_target_bytes), 1u, 0u,
                             &patched_handle, &patched_slot, &fn, &cnt,
                             &pers) == WafexPersistentBlockReady);
  assert(pers == 1u && cache->active == 3u && st.live_count == 3u);
  assert(WafexExtCacheChainRegister(cache, from_handle, from_slot, 0u,
                                    patched_handle, patched_slot,
                                    &tail_slot) == 1);
  assert(tail_slot == (uint32_t)patched_slot);
  assert(WafexExtCacheChainResolve(cache, from_handle, from_slot, 0u,
                                   &stale_target, &stale_slot, 0) == 1);
  assert(stale_target == patched_handle && stale_slot == patched_slot);
  assert(WafexExtCacheReleaseAll(cache) == 1);
  assert(cache->active == 0u && st.live_count == 0u);
  assert(WafexExtCacheChainSetEnabled(cache, 0u) == 1);
  assert(WafexExtCacheSetMTrackInvalidationDiagnosticsV1(cache, 0u) == 1);
  }
  fprintf(stderr,
          "MTRACK_DIRECT_LINK_INVALIDATION=PASS incoming=cleared outgoing=cleared tail_slots=0 active=0\n");
#endif

  WafexExtCacheSetMTrackEnabled(cache, 0u);

  // 3. Duplicate (as_id, pc) stale-retire.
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

  // An unrelated writable-alias notification must not advance cache/tail
  // epochs or force a data-cache flush when no installed code matches.
  const uint64_t alias_skip_epoch = cache->epoch;
  const uint32_t alias_skip_active = cache->active;
  st.queued[0].kind = WafexExtCacheInvWritableAlias;
  st.queued[0].as_id = 1;
  st.queued[0].va_start = 0;
  st.queued[0].va_end = 0;
  st.queued[0].phys_pfn = 99000u;
  st.queued_count = 1;
  assert(hooks.sync_invalidation(hooks.opaque, &epoch, &flags) == 1);
  assert(flags == 0u && cache->epoch == alias_skip_epoch &&
         cache->active == alias_skip_active);
  fprintf(stderr,
          "MTRACK_STAGE3_UNTRACKED_ALIAS_ZERO_COLLATERAL=PASS blocks=0 flags=0 tail_epoch_delta=0\n");

  // 5. WritableAlias (Order-B) invalidation by a tracked phys_pfn still
  // retires matching code and requests the required flush/single-step path.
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

  // Ring overflow is fail-closed and synchronously releases every live slot.
  prepare_one(cache, 1, 0x4100000ull, 4100u, 1, 0);
  assert(hooks.install_block(hooks.opaque, 0x4100000ull, bytes, 4, 16, 0, &h,
                             &slot, &fn, &cnt, &pers) ==
         WafexPersistentBlockReady);
  assert(cache->active == 1u && st.live_count == 1u);
  st.queued_count = 0u;
  st.queued_overflow = 1u;
  assert(hooks.sync_invalidation(hooks.opaque, &epoch, &flags) == 1);
  assert(cache->active == 0u && st.live_count == 0u);
  fprintf(stderr, "MTrack cache test: overflow flush balanced\n");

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

  test_stage2_adapter_links(cache);
  test_stage3_rwx_cache_reuse(cache);

  free(cache);
  printf("FREESTANDING_CODECACHE_UNIT_PASS\n");
  return 0;
}
