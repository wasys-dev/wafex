// SPDX-License-Identifier: MIT
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ExternalCodeCacheFreestanding.h"
#include "ExternalGuestIsa.h"

static uint64_t g_next_handle = 1;
static uint64_t g_next_slot = 1;
static int g_install_calls = 0;

static int mock_compile(void *opaque, uint64_t guest_pc,
                        const uint8_t *x86_bytes, uint32_t x86_len,
                        uint32_t limit, uint32_t *out_decoded,
                        uint8_t *out_wasm, uint32_t out_cap) {
  (void)opaque;
  (void)guest_pc;
  (void)x86_bytes;
  (void)x86_len;
  (void)limit;
  assert(out_cap >= 4);
  out_wasm[0] = 0x00;
  out_wasm[1] = 0x61;
  out_wasm[2] = 0x73;
  out_wasm[3] = 0x6d;
  *out_decoded = 1;
  return 4;
}

static uint64_t dummy_block(uint64_t f) { (void)f; return 0; }

static int mock_install(void *opaque, const uint8_t *bytes, uint32_t len,
                        uint64_t *out_handle, uint64_t *out_slot,
                        WafexSnapshotBlock *out_fn) {
  (void)opaque;
  (void)bytes;
  (void)len;
  g_install_calls++;
  *out_handle = g_next_handle++;
  *out_slot = g_next_slot++;
  *out_fn = dummy_block;
  return 1; // nonzero = success
}

static int mock_release_batch(void *opaque, const uint64_t *handles,
                              uint32_t count, uint32_t *out_released) {
  (void)opaque;
  (void)handles;
  *out_released = count;
  return 1;
}

static int mock_release_all(void *opaque) {
  (void)opaque;
  return 1;
}

static int mock_resolve_pfn(void *opaque, uint64_t guest_va,
                            uint64_t *out_pfn) {
  (void)opaque;
  *out_pfn = ((guest_va & ~0xfffULL) == 0x401000ULL) ? 0x10ULL : 0x20ULL;
  return 1;
}

static void prep(struct WafexExtCache *cache, uint64_t as_id, uint32_t mode,
                 uint64_t pc, uint64_t pfn) {
  struct WafexExtCachePage pg;
  memset(&pg, 0, sizeof(pg));
  pg.guest_page_base = pc & ~0xfffULL;
  pg.phys_pfn = pfn;
  pg.page_generation = 1;
  pg.writable = 0;
  assert(WafexExtCachePrepareBlock(cache, as_id, mode, pc, 1, &pg, 1, 1, 0, 0) != 0);
}

int main(void) {
  // 1. Identity & round-trip checks
  assert(WafexExtCachePackIsaMode(WafexGuestIsaX86_64, 0) == 0u);
  for (uint32_t isa = 0; isa <= WafexGuestIsaRiscV64; ++isa) {
    for (uint32_t mode = 0; mode < 256u; mode += 51u) {
      uint32_t packed = WafexExtCachePackIsaMode(isa, mode);
      assert(WafexExtCacheUnpackIsa(packed) == isa);
      assert(WafexExtCacheUnpackMode(packed) == mode);
    }
  }

  // 1b. SnapshotCompiler Request.dispatch ISA packing & honest support query
  for (uint32_t dm = 0; dm <= 2u; ++dm) {
    assert(WafexSnapshotPackDispatch(WafexGuestIsaX86_64, dm) == dm);
    assert(WafexSnapshotUnpackIsa(dm) == WafexGuestIsaX86_64);
    assert(WafexSnapshotUnpackDispatchMode(dm) == dm);
    uint32_t a64 = WafexSnapshotPackDispatch(WafexGuestIsaArm64, dm);
    assert(WafexSnapshotUnpackIsa(a64) == WafexGuestIsaArm64);
    assert(WafexSnapshotUnpackDispatchMode(a64) == dm);
  }
  assert(WafexSnapshotIsArchSupported(WafexGuestIsaX86_64) == 1);
  assert(WafexSnapshotIsArchSupported(WafexGuestIsaArm64) == 0);
  assert(WafexSnapshotIsArchSupported(WafexGuestIsaRiscV64) == 0);

  // 2. X86_64 and Arm64 at the exact same (as_id, guest_pc) never collide.
  static struct WafexExtCache cache;
  struct WafexExtCacheGlue glue;
  memset(&glue, 0, sizeof(glue));
  glue.compile_snapshot = mock_compile;
  glue.install_module = mock_install;
  glue.release_batch = mock_release_batch;
  glue.release_all = mock_release_all;
  glue.resolve_pfn = mock_resolve_pfn;
  WafexExtCacheInit(&cache, &glue);
  WafexExtCacheSetEnabled(&cache, 1);

  const uint32_t x86_mode = WafexExtCachePackIsaMode(WafexGuestIsaX86_64, 0);
  const uint32_t a64_mode = WafexExtCachePackIsaMode(WafexGuestIsaArm64, 0);
  const uint64_t as_id = 1;
  const uint64_t pc = 0x401000ULL;
  const uint64_t other_pc = 0x501000ULL;
  const unsigned char code[4] = {0x90, 0x90, 0x90, 0x90};

  uint64_t h1 = 0, s1 = 0, h2 = 0, s2 = 0, h3 = 0, s3 = 0;
  WafexSnapshotBlock fn = NULL;
  unsigned cnt = 0, wr = 0, pers = 0;

  // Install X86_64 @ (as=1, pc=0x401000, pfn=0x10)
  prep(&cache, as_id, x86_mode, pc, 0x10);
  assert(WafexExtCacheInstallBlock(&cache, pc, code, 4, 1, 0, &h1, &s1, &fn, &cnt, &pers) == WafexPersistentBlockReady);
  assert(pers == 1);

  // Lookup Arm64 @ same (as=1, pc=0x401000) MUST MISS
  prep(&cache, as_id, a64_mode, pc, 0x10);
  assert(WafexExtCacheLookupBlock(&cache, pc, 1, &h2, &s2, &fn, &cnt, &wr) == WafexPersistentBlockMiss);

  // Install Arm64 @ same (as=1, pc=0x401000, pfn=0x10)
  prep(&cache, as_id, a64_mode, pc, 0x10);
  assert(WafexExtCacheInstallBlock(&cache, pc, code, 4, 1, 0, &h2, &s2, &fn, &cnt, &pers) == WafexPersistentBlockReady);
  assert(pers == 1 && h1 != h2 && s1 != s2);

  // Install unrelated block @ pfn=0x20
  prep(&cache, as_id, a64_mode, other_pc, 0x20);
  assert(WafexExtCacheInstallBlock(&cache, other_pc, code, 4, 1, 0, &h3, &s3, &fn, &cnt, &pers) == WafexPersistentBlockReady);

  // Both X86_64 and Arm64 @ pc hit their own distinct handles
  prep(&cache, as_id, x86_mode, pc, 0x10);
  assert(WafexExtCacheLookupBlock(&cache, pc, 1, &h1, &s1, &fn, &cnt, &wr) == WafexPersistentBlockReady);
  prep(&cache, as_id, a64_mode, pc, 0x10);
  assert(WafexExtCacheLookupBlock(&cache, pc, 1, &h2, &s2, &fn, &cnt, &wr) == WafexPersistentBlockReady);
  assert(h1 != h2 && s1 != s2);

  // 3. Phys-PFN invalidation drops BOTH X86_64 and Arm64 sharing PFN 0x10,
  //    while unrelated PFN 0x20 remains cached.
  assert(WafexExtCacheInvalidatePhysRange(&cache, 0x10, 0x11) == 2u);
  prep(&cache, as_id, x86_mode, pc, 0x10);
  assert(WafexExtCacheLookupBlock(&cache, pc, 1, &h1, &s1, &fn, &cnt, &wr) == WafexPersistentBlockMiss);
  prep(&cache, as_id, a64_mode, pc, 0x10);
  assert(WafexExtCacheLookupBlock(&cache, pc, 1, &h2, &s2, &fn, &cnt, &wr) == WafexPersistentBlockMiss);
  prep(&cache, as_id, a64_mode, other_pc, 0x20);
  assert(WafexExtCacheLookupBlock(&cache, other_pc, 1, &h3, &s3, &fn, &cnt, &wr) == WafexPersistentBlockReady);

  assert(WafexExtCacheReleaseAll(&cache) == 1);
  printf("EXTERNAL_GUEST_ISA_PASS installs=%d\n", g_install_calls);
  return 0;
}
