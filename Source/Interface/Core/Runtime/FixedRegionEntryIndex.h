// SPDX-License-Identifier: MIT
#pragma once

#include <stddef.h>
#include <stdint.h>
#include "ExternalCodeCacheFreestanding.h"

#if defined(__wasm_simd128__)
#include <wasm_simd128.h>
#endif

// Private, caller-owned hints. Keep one index per VM/CPU ownership domain.
// The caller must serialize accesses and clear it when that domain is reset.
// Nothing in this index authorizes execution: the adapter must revalidate the
// root installation, current source bytes, permissions, mode, and limit.
#ifndef WAFEX_FIXED_REGION_INDEX_CAPACITY
#define WAFEX_FIXED_REGION_INDEX_CAPACITY 4096u
#endif

#define WAFEX_FIXED_REGION_MAX_ENTRIES 256u
#define WAFEX_FIXED_REGION_PAGE_BYTES 4096u

// These are assertions from the trusted compiler, not properties inferred from
// offsets, a module tag, or a hash. Installation success is a separate input.
#define WAFEX_FIXED_REGION_CERT_FIXED_PC (1u << 0)
#define WAFEX_FIXED_REGION_CERT_SINGLE_PAGE (1u << 1)
#define WAFEX_FIXED_REGION_CERT_READ_ONLY (1u << 2)
#define WAFEX_FIXED_REGION_CERT_REQUIRED \
  (WAFEX_FIXED_REGION_CERT_FIXED_PC | WAFEX_FIXED_REGION_CERT_SINGLE_PAGE | \
   WAFEX_FIXED_REGION_CERT_READ_ONLY)

#if defined(__cplusplus)
static_assert(WAFEX_FIXED_REGION_INDEX_CAPACITY >= 2u &&
              (WAFEX_FIXED_REGION_INDEX_CAPACITY &
               (WAFEX_FIXED_REGION_INDEX_CAPACITY - 1u)) == 0u &&
              WAFEX_FIXED_REGION_INDEX_CAPACITY <= 65536u,
              "fixed region index capacity must be a power of two in [2,65536]");
#else
_Static_assert(WAFEX_FIXED_REGION_INDEX_CAPACITY >= 2u &&
               (WAFEX_FIXED_REGION_INDEX_CAPACITY &
                (WAFEX_FIXED_REGION_INDEX_CAPACITY - 1u)) == 0u &&
               WAFEX_FIXED_REGION_INDEX_CAPACITY <= 65536u,
               "fixed region index capacity must be a power of two in [2,65536]");
#endif

// Integer metadata only; no code pointer or guest-memory reference. An
// entry_index of zero denotes an empty line. The root itself is never indexed.
// The compact representation rejects limits that cannot fit in uint16_t.
struct WafexFixedRegionEntryHint {
  uint64_t root_pc;
  uint64_t handle;
  uint64_t table_slot;
  uint64_t as_id;
  uint64_t mode;
  uint16_t source_length;
  uint16_t compile_limit;
  uint16_t entry_offset;
  uint16_t entry_index;
};

#if defined(__cplusplus)
static_assert(sizeof(WafexFixedRegionEntryHint) == 48u, "unexpected hint layout");
#else
_Static_assert(sizeof(struct WafexFixedRegionEntryHint) == 48u, "unexpected hint layout");
#endif

struct WafexFixedRegionEntryIndex {
  struct WafexFixedRegionEntryHint lines[WAFEX_FIXED_REGION_INDEX_CAPACITY];
};

// Filled only after the exact module was successfully installed. The producer
// must bind proof_flags to that same compilation and original installation.
// source_length covers the full certified source range starting at root_pc.
struct WafexFixedRegionInstall {
  uint64_t root_pc;
  uint64_t handle;
  uint64_t table_slot;
  uint64_t as_id;
  uint64_t mode;
  uint32_t source_length;
  uint32_t compile_limit;
  uint32_t proof_flags;
  uint32_t installed;
};

static inline void WafexFixedRegionEntryIndexClear(struct WafexFixedRegionEntryIndex *index) {
  if (index != NULL) {
    __builtin_memset(index, 0, sizeof(*index));
  }
}

// Hashes select a single replaceable line only. Every lookup checks the full
// key and reconstructs the target PC from the stored root and offset.
static inline size_t WafexFixedRegionEntryIndexSlot(uint64_t pc, uint64_t as_id,
                                                     uint64_t mode, uint32_t limit) {
  uint64_t x = pc;
  x ^= as_id + UINT64_C(0x9e3779b97f4a7c15) + (x << 6) + (x >> 2);
  x ^= mode + UINT64_C(0x9e3779b97f4a7c15) + (x << 6) + (x >> 2);
  x ^= (uint64_t)limit * UINT64_C(0xd6e8feb86659fd93);
  x ^= x >> 30;
  x *= UINT64_C(0xbf58476d1ce4e5b9);
  x ^= x >> 27;
  x *= UINT64_C(0x94d049bb133111eb);
  x ^= x >> 31;
  return (size_t)(x & (WAFEX_FIXED_REGION_INDEX_CAPACITY - 1u));
}

// Accept the complete, strictly increasing compiler-certified offset list or
// reject it without changing the index. Offsets are byte offsets from root_pc.
// A successful insert means the list was accepted, not that every line remains
// resident: entries can evict each other on hash collisions.
static inline int WafexFixedRegionEntryIndexInsert(
    struct WafexFixedRegionEntryIndex *index,
    const struct WafexFixedRegionInstall *install,
    const uint32_t *offsets, uint32_t count) {
  uint32_t i;
  if (index == NULL || install == NULL || offsets == NULL ||
      install->installed != 1u ||
      install->proof_flags != WAFEX_FIXED_REGION_CERT_REQUIRED ||
      install->handle == 0u || install->source_length == 0u ||
      install->source_length > WAFEX_FIXED_REGION_PAGE_BYTES ||
      install->compile_limit > UINT16_MAX ||
      count < 2u || count > WAFEX_FIXED_REGION_MAX_ENTRIES ||
      count > install->source_length || offsets[0] != 0u) {
    return 0;
  }
  if (install->root_pc > UINT64_MAX - (install->source_length - 1u) ||
      (install->root_pc & (WAFEX_FIXED_REGION_PAGE_BYTES - 1u)) >
          WAFEX_FIXED_REGION_PAGE_BYTES - install->source_length) {
    return 0;
  }
  for (i = 1u; i < count; ++i) {
    if (offsets[i] <= offsets[i - 1u] || offsets[i] >= install->source_length) {
      return 0;
    }
  }
  for (i = 1u; i < count; ++i) {
    uint64_t pc = install->root_pc + offsets[i];
    size_t slot = WafexFixedRegionEntryIndexSlot(pc, install->as_id,
                                                  install->mode, install->compile_limit);
    struct WafexFixedRegionEntryHint hint;
    hint.root_pc = install->root_pc;
    hint.handle = install->handle;
    hint.table_slot = install->table_slot;
    hint.as_id = install->as_id;
    hint.mode = install->mode;
    hint.source_length = (uint16_t)install->source_length;
    hint.compile_limit = (uint16_t)install->compile_limit;
    hint.entry_offset = (uint16_t)offsets[i];
    hint.entry_index = (uint16_t)i;
    index->lines[slot] = hint;
  }
  return 1;
}

// A hit is only a hint for a non-root entry. The caller must pass it to the
// adapter's normal root lookup and validation before using any installation.
// On a miss, out_hint is cleared. It must not alias the index.
static inline int WafexFixedRegionEntryIndexLookup(
    const struct WafexFixedRegionEntryIndex *index, uint64_t pc,
    uint64_t as_id, uint64_t mode, uint32_t limit,
    struct WafexFixedRegionEntryHint *out_hint) {
  const struct WafexFixedRegionEntryHint *line;
  if (out_hint == NULL) {
    return 0;
  }
  if (index == NULL || limit > UINT16_MAX) {
    __builtin_memset(out_hint, 0, sizeof(*out_hint));
    return 0;
  }
  line = &index->lines[WafexFixedRegionEntryIndexSlot(pc, as_id, mode, limit)];
  if (line->entry_index == 0u || line->entry_offset == 0u ||
      line->entry_offset >= line->source_length ||
      line->as_id != as_id || line->mode != mode || line->compile_limit != limit ||
      pc < line->root_pc || pc - line->root_pc != line->entry_offset) {
    __builtin_memset(out_hint, 0, sizeof(*out_hint));
    return 0;
  }
  *out_hint = *line;
  return 1;
}

// Called immediately after a persistent installation. The normal cache consumes
// prepared.valid on installation; use the caller's immutable pre-install copy.
static inline int WafexFixedRegionRemember(
    struct WafexFixedRegionEntryIndex *index,
    const struct WafexExtCachePrepared *prepared, uint64_t root_pc,
    uint32_t decoded, uint32_t consumed, const uint32_t *offsets,
    uint32_t count, uint64_t handle, uint64_t slot, uint32_t limit) {
  if (!prepared || !prepared->valid || !prepared->as_id ||
      prepared->guest_pc != root_pc || prepared->block_count != decoded ||
      !decoded || decoded > limit || limit <= 1u || !slot ||
      prepared->page_count != 1u || prepared->effective_writable ||
      prepared->pages[0].writable || prepared->need_data_cache_flush ||
      prepared->pages[0].guest_page_base != (root_pc & ~UINT64_C(4095)) ||
      prepared->source_len < consumed ||
      (prepared->proven_hash_len && prepared->proven_hash_len < consumed))
    return 0;
  const struct WafexFixedRegionInstall install = {
    root_pc, handle, slot, prepared->as_id, prepared->mode,
    consumed, limit, WAFEX_FIXED_REGION_CERT_REQUIRED, 1u
  };
  return WafexFixedRegionEntryIndexInsert(index, &install, offsets, count);
}

// Bounded direct-mapped source receipts. Loss or replacement of a receipt
// simply makes an index hint unusable, never a reason to skip verification.
#define WAFEX_FIXED_RECEIPTS 2048u
struct WafexFixedReceipt {
  uint64_t handle, slot, root_pc;
  uint32_t length, decoded;
  unsigned char bytes[WAFEX_SNAPSHOT_DISPATCH_MAX_GUEST_BYTES];
};
struct WafexResidentRegions {
  struct WafexFixedRegionEntryIndex index;
  struct WafexFixedReceipt proofs[WAFEX_FIXED_RECEIPTS];
  uint64_t installed, hints, reused;
};
static inline struct WafexFixedReceipt *WafexFixedProof(
    struct WafexResidentRegions *r, uint64_t slot) {
  return &r->proofs[slot % WAFEX_FIXED_RECEIPTS];
}
static inline void WafexRememberResident(
    struct WafexResidentRegions *r, const struct WafexExtCachePrepared *p,
    uint64_t root, unsigned decoded, unsigned consumed, const uint32_t *offsets,
    unsigned count, uint64_t handle, uint64_t slot, unsigned limit,
    const unsigned char *input, unsigned length) {
  if (!input || !length || length > WAFEX_SNAPSHOT_DISPATCH_MAX_GUEST_BYTES ||
      length > 4096u - (root & 4095u) || consumed > length ||
      !p || length != p->source_len ||
      !WafexFixedRegionRemember(&r->index, p, root, decoded, consumed, offsets,
                                count, handle, slot, limit)) return;
  struct WafexFixedReceipt *proof = WafexFixedProof(r, slot);
  proof->handle = handle;
  proof->slot = slot;
  proof->root_pc = root;
  proof->decoded = decoded;
  proof->length = length;
  __builtin_memcpy(proof->bytes, input, length);
  ++r->installed;
}

// Compare only the authorized range. Both inputs may be unaligned; the
// fixed-size copies avoid alignment and aliasing assumptions without libc.
static inline int WafexResidentBytesEqual(
    const unsigned char *left, const unsigned char *right, unsigned length) {
#if defined(__wasm_simd128__)
  while (length >= 64u) {
    const v128_t d0 = wasm_v128_xor(wasm_v128_load(left), wasm_v128_load(right));
    const v128_t d1 = wasm_v128_xor(wasm_v128_load(left + 16), wasm_v128_load(right + 16));
    const v128_t d2 = wasm_v128_xor(wasm_v128_load(left + 32), wasm_v128_load(right + 32));
    const v128_t d3 = wasm_v128_xor(wasm_v128_load(left + 48), wasm_v128_load(right + 48));
    if (wasm_v128_any_true(wasm_v128_or(wasm_v128_or(d0, d1), wasm_v128_or(d2, d3))))
      return 0;
    left += 64;
    right += 64;
    length -= 64;
  }
  while (length >= 16u) {
    if (wasm_v128_any_true(wasm_v128_xor(wasm_v128_load(left), wasm_v128_load(right))))
      return 0;
    left += 16;
    right += 16;
    length -= 16;
  }
#endif
  while (length >= sizeof(uint64_t)) {
    uint64_t a, b;
    __builtin_memcpy(&a, left, sizeof(a));
    __builtin_memcpy(&b, right, sizeof(b));
    if (a != b) return 0;
    left += sizeof(a);
    right += sizeof(b);
    length -= sizeof(a);
  }
  while (length) {
    if (*left++ != *right++) return 0;
    --length;
  }
  return 1;
}

// Called only after an ordinary miss and a fresh immutable execute grant.
// The entire root range fits the very same grant. Only the VA key changes
// temporarily, never the generation, access mode or page identity. Restore the
// original preparation before any callback, including slot resolution.
static inline int WafexLookupResident(
    struct WafexResidentRegions *r, struct WafexExtCache *cache,
    uint64_t pc, unsigned limit, const unsigned char *page,
    uint64_t *handle, uint64_t *slot, WafexSnapshotBlock *fn, unsigned *count) {
  struct WafexExtCachePrepared *p = &cache->prepared;
  struct WafexFixedRegionEntryHint hint;
  if (!page || !cache->enabled || !cache->glue.resolve_slot ||
      cache->need_data_cache_flush || cache->force_single_step ||
      !p->valid || p->guest_pc != pc || p->page_count != 1u ||
      p->effective_writable || p->need_data_cache_flush || p->pages[0].writable ||
      p->pages[0].guest_page_base != (pc & ~UINT64_C(4095)) ||
      !WafexFixedRegionEntryIndexLookup(&r->index, pc, p->as_id, p->mode,
                                       limit, &hint)) return 0;
  ++r->hints;
  const struct WafexFixedReceipt *proof = WafexFixedProof(r,hint.table_slot);
  if (proof->handle != hint.handle || proof->slot != hint.table_slot ||
      proof->root_pc != hint.root_pc || !proof->decoded || proof->decoded > limit ||
      proof->length < hint.source_length ||
      proof->length > 4096u - (hint.root_pc & 4095u) ||
      (hint.root_pc >> 12) != (pc >> 12)) return 0;
  p->guest_pc = hint.root_pc;
  const struct WafexExtCacheEntry *root = WafexExtCacheFindPreparedEntry(
      cache, hint.as_id, hint.mode, hint.root_pc, hint.handle, hint.table_slot);
  p->guest_pc = pc;
  if (!root || root->writable || root->page_count != 1u ||
      !root->source_hash_valid || root->source_len != proof->length ||
      root->count != proof->decoded || !root->fn) return 0;
  const unsigned char *current = page + (hint.root_pc & 4095u);
  if (!WafexResidentBytesEqual(current, proof->bytes, proof->length)) return 0;
  uint64_t active_slot = 0;
  WafexSnapshotBlock active_fn = 0;
  const uint64_t epoch = cache->epoch, serial = cache->invalidation_serial;
  if (!cache->glue.resolve_slot(cache->glue.user_data, hint.handle, hint.table_slot,
                               &active_slot, &active_fn) ||
      active_slot != hint.table_slot || !active_fn || active_fn != root->fn ||
      epoch != cache->epoch || serial != cache->invalidation_serial ||
      !root->valid || root->handle != hint.handle || cache->need_data_cache_flush)
    return 0;
  *handle = hint.handle;
  *slot = active_slot;
  *fn = active_fn;
  *count = proof->decoded;
  ++r->reused;
  return 1;
}
