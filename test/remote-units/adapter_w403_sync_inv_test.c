// SPDX-License-Identifier: MIT
#include "ExternalCodeCacheAdapter.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

struct MockState {
  uint64_t next_handle;
  uint64_t next_slot;
  uint64_t as_id;
  uint64_t code_gen;
  uint32_t pending_inv;
  uint32_t fail_release_at_call; /* 1-based call index to fail once, 0 = none */
  uint32_t fail_release_calls;   /* fail next N release calls */
  uint32_t release_calls;
  uint32_t released_total;
  uint64_t last_released[16];
  uint32_t tail_epoch_bumps;
  uint32_t flush_calls;
};

static uint64_t dummy_block_fn(uint64_t frame_addr) {
  return frame_addr;
}

static int mock_compile(void *user_data, uint64_t guest_pc,
                        const unsigned char *x86_bytes, unsigned x86_length,
                        unsigned *out_decoded, unsigned char *wasm_bytes,
                        unsigned wasm_capacity, unsigned instruction_limit) {
  (void)user_data;
  (void)guest_pc;
  (void)x86_bytes;
  (void)x86_length;
  (void)instruction_limit;
  if (wasm_capacity < 4u) return WAFEX_EXT_CACHE_ADAPTER_COMPILE_ERROR;
  wasm_bytes[0] = 0x00;
  wasm_bytes[1] = 0x61;
  wasm_bytes[2] = 0x73;
  wasm_bytes[3] = 0x6d;
  *out_decoded = 1u;
  return 4;
}

static int mock_describe(void *user_data, uint64_t guest_pc,
                         unsigned source_length,
                         struct WafexExternalCodeCacheBlockMetadata *out) {
  struct MockState *s = (struct MockState *)user_data;
  uint64_t p0 = guest_pc & ~4095ull;
  uint64_t last = (guest_pc & 4095ull) + (uint64_t)source_length - 1ull;
  uint32_t pages = (uint32_t)(last / 4096ull + 1ull);
  uint32_t i;
  memset(out, 0, sizeof(*out));
  out->as_id = s->as_id;
  out->mode = 1u;
  out->global_code_gen = s->code_gen;
  out->page_count = pages;
  out->effective_writable = 1u;
  for (i = 0u; i < pages && i < WAFEX_EXT_CACHE_MAX_PAGES; ++i) {
    out->pages[i].guest_page_base = p0 + (uint64_t)i * 4096ull;
    out->pages[i].phys_pfn = 0x100u + (p0 >> 12) + i;
    out->pages[i].page_generation = 1u;
    out->pages[i].writable = 1u;
  }
  return 1;
}

static int mock_poll(void *user_data, struct WafexExtCacheInvEvent *out_events,
                     uint32_t max_events, uint32_t *out_count,
                     int *out_overflowed, uint64_t *out_as_id,
                     uint64_t *out_global_code_gen,
                     uint32_t *out_need_data_cache_flush) {
  struct MockState *s = (struct MockState *)user_data;
  *out_count = 0u;
  *out_overflowed = 0;
  *out_as_id = s->as_id;
  *out_global_code_gen = s->code_gen;
  *out_need_data_cache_flush = 0u;
  if (s->pending_inv != 0u && max_events > 0u) {
    memset(&out_events[0], 0, sizeof(out_events[0]));
    out_events[0].kind = WafexExtCacheInvFlushAll;
    *out_count = 1u;
    s->pending_inv = 0u;
  }
  return 0;
}

static int mock_install(void *user_data, const void *wasm_bytes,
                        uint64_t wasm_length, uint64_t *out_handle,
                        WafexSnapshotBlock *out_function,
                        uint64_t *out_table_slot) {
  struct MockState *s = (struct MockState *)user_data;
  (void)wasm_bytes;
  (void)wasm_length;
  *out_handle = ++s->next_handle;
  *out_table_slot = ++s->next_slot;
  *out_function = dummy_block_fn;
  return WAFEX_EXT_CACHE_ADAPTER_Z1_SLOT_OK;
}

static int mock_resolve(void *user_data, uint64_t handle,
                        WafexSnapshotBlock *out_function) {
  (void)user_data;
  (void)handle;
  *out_function = dummy_block_fn;
  return WAFEX_EXT_CACHE_ADAPTER_Z1_SLOT_OK;
}

static int mock_release_batch(void *user_data, const uint64_t *handles,
                              uint32_t count, uint32_t *out_released) {
  struct MockState *s = (struct MockState *)user_data;
  uint32_t i;
  ++s->release_calls;
  if (s->fail_release_at_call != 0u &&
      s->release_calls == s->fail_release_at_call) {
    s->fail_release_at_call = 0u;
    *out_released = 0u;
    return -1;
  }
  if (s->fail_release_calls > 0u) {
    --s->fail_release_calls;
    *out_released = 0u;
    return -1;
  }
  for (i = 0u; i < count; ++i) {
    if (s->released_total < 16u) {
      s->last_released[s->released_total] = handles[i];
    }
    ++s->released_total;
  }
  *out_released = count;
  return WAFEX_EXT_CACHE_ADAPTER_Z1_SLOT_OK;
}

static int mock_release_all(void *user_data) {
  struct MockState *s = (struct MockState *)user_data;
  ++s->release_calls;
  return WAFEX_EXT_CACHE_ADAPTER_Z1_SLOT_OK;
}

static void mock_flush(void *user_data) {
  struct MockState *s = (struct MockState *)user_data;
  ++s->flush_calls;
}

static void mock_bump(void *user_data) {
  struct MockState *s = (struct MockState *)user_data;
  ++s->tail_epoch_bumps;
}

static void setup(struct MockState *s, struct WafexExtCache *cache,
                  struct WafexExternalCodeCacheAdapter *ad) {
  struct WafexExternalCodeCacheZ1Bindings z1;
  memset(s, 0, sizeof(*s));
  s->as_id = 1u;
  s->code_gen = 1u;
  memset(&z1, 0, sizeof(z1));
  z1.user_data = s;
  z1.poll_invalidation = mock_poll;
  z1.install_module = mock_install;
  z1.resolve_handle = mock_resolve;
  z1.release_batch = mock_release_batch;
  z1.release_all = mock_release_all;
  z1.flush_data_cache = mock_flush;
  z1.bump_tail_cache_epoch = mock_bump;
  assert(WafexExternalCodeCacheAdapterInit(ad, cache, mock_compile, s,
                                           mock_describe, s, &z1) == 1);
  assert(WafexExternalCodeCacheAdapterSetPersistentReuse(ad, 1u) == 1);
}

static void install_transient(struct WafexExternalCodeCacheAdapter *ad,
                              uint64_t pc, uint64_t *out_h, uint64_t *out_s) {
  const unsigned char x86[1] = {0xc3};
  WafexSnapshotBlock fn = 0;
  unsigned count = 0u;
  unsigned persistent = 1u;
  assert(WafexExternalCodeCacheAdapterPrepareBlock(ad, pc, 1u, 1u, 1u) == 1);
  assert(WafexExternalCodeCacheAdapterInstallBlock(
             ad, pc, x86, 1u, 1u, 1u, out_h, out_s, &fn, &count,
             &persistent) == WafexPersistentBlockReady);
  assert(persistent == 0u);
  assert(*out_h != 0u);
  assert(*out_s != 0u);
  assert(fn == dummy_block_fn);
}

static void test_retry_after_full_release_failure(void) {
  struct MockState s;
  static struct WafexExtCache cache;
  static struct WafexExternalCodeCacheAdapter ad;
  uint64_t h1 = 0u, s1 = 0u, h2 = 0u, s2 = 0u;
  uint64_t epoch = 0u;
  uint32_t flags = 0u;

  setup(&s, &cache, &ad);
  assert(WafexExternalCodeCacheAdapterSyncInvalidation(&ad, &epoch, &flags) == 1);

  install_transient(&ad, 0x401000u, &h1, &s1);
  install_transient(&ad, 0x402000u, &h2, &s2);
  assert(ad.active_transient == 2u);

  s.pending_inv = 1u;
  s.fail_release_calls = 1u;
  assert(WafexExternalCodeCacheAdapterSyncInvalidation(&ad, &epoch, &flags) == 0);
  assert(ad.active_transient == 2u);

  /* Retry with no new invalidation event: must finish draining h1 and h2. */
  assert(WafexExternalCodeCacheAdapterSyncInvalidation(&ad, &epoch, &flags) == 1);
  assert(ad.active_transient == 0u);
  assert(s.released_total == 2u);
  assert(s.last_released[0] == h1);
  assert(s.last_released[1] == h2);
  assert(WafexExternalCodeCacheAdapterReleaseAll(&ad) == 1);
}

static void test_retry_after_partial_release_failure(void) {
  struct MockState s;
  static struct WafexExtCache cache;
  static struct WafexExternalCodeCacheAdapter ad;
  uint64_t h1 = 0u, s1 = 0u, h2 = 0u, s2 = 0u;
  uint64_t epoch = 0u;
  uint32_t flags = 0u;
  uint32_t tail_slot = 99u;

  setup(&s, &cache, &ad);
#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
  assert(WafexExternalCodeCacheAdapterSetDirectChaining(&ad, 1u) == 1);
#endif
  assert(WafexExternalCodeCacheAdapterSyncInvalidation(&ad, &epoch, &flags) == 1);

  install_transient(&ad, 0x501000u, &h1, &s1);
  install_transient(&ad, 0x502000u, &h2, &s2);
  assert(ad.active_transient == 2u);

  /* Fail on release call #2 so h1 is released and h2 remains pending. */
  s.pending_inv = 1u;
  s.release_calls = 0u;
  s.fail_release_at_call = 2u;
#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
  assert(WafexExternalCodeCacheAdapterResolveTailTarget(
             &ad, h1, s1, 0u, 0x502000u, &tail_slot) == 0u);
  assert(tail_slot == 0u);
#else
  (void)tail_slot;
  assert(WafexExternalCodeCacheAdapterSyncInvalidation(&ad, &epoch, &flags) == 0);
#endif
  assert(ad.active_transient == 1u);
  assert(s.released_total == 1u);
  assert(s.last_released[0] == h1);

  /* Second retry also fails -> must remain pending and keep failing closed. */
  s.fail_release_calls = 1u;
  assert(WafexExternalCodeCacheAdapterSyncInvalidation(&ad, &epoch, &flags) == 0);
  assert(ad.active_transient == 1u);

  /* Third retry succeeds -> drains remaining h2 completely. */
  assert(WafexExternalCodeCacheAdapterSyncInvalidation(&ad, &epoch, &flags) == 1);
  assert(ad.active_transient == 0u);
  assert(s.released_total == 2u);
  assert(s.last_released[1] == h2);
  assert(WafexExternalCodeCacheAdapterReleaseAll(&ad) == 1);
}

static void test_release_all_clears_pending_drain(void) {
  struct MockState s;
  static struct WafexExtCache cache;
  static struct WafexExternalCodeCacheAdapter ad;
  uint64_t h1 = 0u, s1 = 0u;
  uint64_t epoch = 0u;
  uint32_t flags = 0u;
  uint32_t calls_before = 0u;

  setup(&s, &cache, &ad);
  assert(WafexExternalCodeCacheAdapterSyncInvalidation(&ad, &epoch, &flags) == 1);
  install_transient(&ad, 0x601000u, &h1, &s1);
  s.pending_inv = 1u;
  s.fail_release_calls = 1u;
  assert(WafexExternalCodeCacheAdapterSyncInvalidation(&ad, &epoch, &flags) == 0);
  assert(ad.active_transient == 1u);

  assert(WafexExternalCodeCacheAdapterReleaseAll(&ad) == 1);
  assert(ad.active_transient == 0u);

  calls_before = s.release_calls;
  assert(WafexExternalCodeCacheAdapterSyncInvalidation(&ad, &epoch, &flags) == 1);
  assert(s.release_calls == calls_before);
}

int main(void) {
  test_retry_after_full_release_failure();
  test_retry_after_partial_release_failure();
  test_release_all_clears_pending_drain();
  printf("PASS adapter_w403_sync_inv_test sizeof_adapter=%zu\n",
         sizeof(struct WafexExternalCodeCacheAdapter));
  return 0;
}
