// SPDX-License-Identifier: MIT
#include "ExternalCodeCacheFreestanding.h"

#define WAFEX_EXT_CACHE_PAGE_SIZE 4096ull
#define WAFEX_EXT_CACHE_UINT32_MAX 0xffffffffull

#if defined(WAFEX_EXT_CACHE_TEST_ALLOC_PROBES)
uint32_t WafexExtCacheTestAllocProbeCount;
#endif

#if defined(WAFEX_EXT_CACHE_TEST_LOOKUP_PROBES)
uint32_t WafexExtCacheTestL1ProbeCount;
uint32_t WafexExtCacheTestHashProbeCount;
#endif

static void zero_bytes(void *ptr, size_t n) {
  unsigned char *p = (unsigned char *)ptr;
  size_t i = 0;
  for (; i < n; ++i) {
    p[i] = 0;
  }
}

static void zero_u32_array(uint32_t *arr, size_t count) {
  size_t i = 0;
  for (; i < count; ++i) {
    arr[i] = 0u;
  }
}

static uint64_t mix_key(uint64_t as_id, uint64_t mode, uint64_t guest_pc) {
  uint64_t h = as_id * 0x9e3779b97f4a7c15ull;
  h ^= mode * 0xbf58476d1ce4e5b9ull;
  h ^= guest_pc * 0x94d049bb133111ebull;
  h ^= (h >> 30);
  h *= 0xbf58476d1ce4e5b9ull;
  h ^= (h >> 27);
  h *= 0x94d049bb133111ebull;
  h ^= (h >> 31);
  return h;
}

#define SIPROUND(v0, v1, v2, v3) do { \
  (v0) += (v1); (v1) = ((v1) << 13) | ((v1) >> 51); (v1) ^= (v0); \
  (v0) = ((v0) << 32) | ((v0) >> 32); \
  (v2) += (v3); (v3) = ((v3) << 16) | ((v3) >> 48); (v3) ^= (v2); \
  (v0) += (v3); (v3) = ((v3) << 21) | ((v3) >> 43); (v3) ^= (v0); \
  (v2) += (v1); (v1) = ((v1) << 17) | ((v1) >> 47); (v1) ^= (v2); \
  (v2) = ((v2) << 32) | ((v2) >> 32); \
} while (0)

static inline uint64_t load_le64(const unsigned char *p) {
#if defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__) && \
    (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
  uint64_t v = 0u;
  __builtin_memcpy(&v, p, sizeof(v));
  return v;
#else
  return ((uint64_t)p[0]) | ((uint64_t)p[1] << 8) |
         ((uint64_t)p[2] << 16) | ((uint64_t)p[3] << 24) |
         ((uint64_t)p[4] << 32) | ((uint64_t)p[5] << 40) |
         ((uint64_t)p[6] << 48) | ((uint64_t)p[7] << 56);
#endif
}

// Single-pass SipHash-2-4-128 (Aumasson-Bernstein 2012) hashes 100% of every
// byte in [0, length) once instead of two separate passes over byte loads.
// The guest page identity, mode, and exact source length are checked separately.
// NOTE: compiler.wasm does not yet return consumed_x86_bytes, so hashing a
// shorter prefix than source_length would be unsound; keep full-window hash.
static void source_fingerprint(const unsigned char *source, uint32_t length,
                               uint64_t *out_lo, uint64_t *out_hi) {
  const uint64_t key0 = 0x0706050403020100ull;
  const uint64_t key1 = 0x0f0e0d0c0b0a0908ull;
  uint64_t v0 = 0x736f6d6570736575ull ^ key0;
  uint64_t v1 = (0x646f72616e646f6dull ^ key1) ^ 0xeeull;
  uint64_t v2 = 0x6c7967656e657261ull ^ key0;
  uint64_t v3 = 0x7465646279746573ull ^ key1;
  uint32_t offset = 0u;
  for (; length - offset >= 8u; offset += 8u) {
    uint64_t message = load_le64(source + offset);
    v3 ^= message;
    SIPROUND(v0, v1, v2, v3);
    SIPROUND(v0, v1, v2, v3);
    v0 ^= message;
  }
  uint64_t tail = (uint64_t)length << 56;
  uint32_t rem = length - offset;
  switch (rem) {
  case 7u: tail |= (uint64_t)source[offset + 6u] << 48; /* fallthrough */
  case 6u: tail |= (uint64_t)source[offset + 5u] << 40; /* fallthrough */
  case 5u: tail |= (uint64_t)source[offset + 4u] << 32; /* fallthrough */
  case 4u: tail |= (uint64_t)source[offset + 3u] << 24; /* fallthrough */
  case 3u: tail |= (uint64_t)source[offset + 2u] << 16; /* fallthrough */
  case 2u: tail |= (uint64_t)source[offset + 1u] << 8;  /* fallthrough */
  case 1u: tail |= (uint64_t)source[offset + 0u];       /* fallthrough */
  default: break;
  }
  v3 ^= tail;
  SIPROUND(v0, v1, v2, v3);
  SIPROUND(v0, v1, v2, v3);
  v0 ^= tail;
  v2 ^= 0xeeull;
  SIPROUND(v0, v1, v2, v3);
  SIPROUND(v0, v1, v2, v3);
  SIPROUND(v0, v1, v2, v3);
  SIPROUND(v0, v1, v2, v3);
  *out_lo = v0 ^ v1 ^ v2 ^ v3;
  v1 ^= 0xddull;
  SIPROUND(v0, v1, v2, v3);
  SIPROUND(v0, v1, v2, v3);
  SIPROUND(v0, v1, v2, v3);
  SIPROUND(v0, v1, v2, v3);
  *out_hi = v0 ^ v1 ^ v2 ^ v3;
}

// C2 W126: domain-separated 128-bit SipHash-2-4 combining page 0 [0, len0)
// and page 1 [0, len1) without any stack buffer or (AB, C)==(A, BC) collision.
static void source_fingerprint_2page(const unsigned char *p0, uint32_t len0,
                                     const unsigned char *p1, uint32_t len1,
                                     uint64_t *out_lo, uint64_t *out_hi) {
  uint64_t lo0 = 0u, hi0 = 0u, lo1 = 0u, hi1 = 0u;
  source_fingerprint(p0, len0, &lo0, &hi0);
  source_fingerprint(p1, len1, &lo1, &hi1);
  const uint64_t key0 = 0x50325f5349503234ull;
  const uint64_t key1 = (uint64_t)len0 | ((uint64_t)len1 << 32);
  uint64_t v0 = 0x736f6d6570736575ull ^ key0;
  uint64_t v1 = (0x646f72616e646f6dull ^ key1) ^ 0xeeull;
  uint64_t v2 = 0x6c7967656e657261ull ^ key0;
  uint64_t v3 = 0x7465646279746573ull ^ key1;
  const uint64_t words[4] = { lo0, hi0, lo1, hi1 };
  for (uint32_t i = 0u; i < 4u; ++i) {
    v3 ^= words[i];
    SIPROUND(v0, v1, v2, v3);
    SIPROUND(v0, v1, v2, v3);
    v0 ^= words[i];
  }
  v2 ^= 0xeeull;
  SIPROUND(v0, v1, v2, v3);
  SIPROUND(v0, v1, v2, v3);
  SIPROUND(v0, v1, v2, v3);
  SIPROUND(v0, v1, v2, v3);
  *out_lo = v0 ^ v1 ^ v2 ^ v3;
  v1 ^= 0xddull;
  SIPROUND(v0, v1, v2, v3);
  SIPROUND(v0, v1, v2, v3);
  SIPROUND(v0, v1, v2, v3);
  SIPROUND(v0, v1, v2, v3);
  *out_hi = v0 ^ v1 ^ v2 ^ v3;
}

#undef SIPROUND

static uint64_t pfn_key_hash(uint64_t phys_pfn0, uint64_t phys_pfn1,
                             uint64_t guest_pc, uint64_t mode) {
  return mix_key(phys_pfn0, mode ^ (phys_pfn1 * 0x9e3779b97f4a7c15ull),
                 (phys_pfn1 >> 1) ^ guest_pc);
}

static uint32_t presence_index(uint64_t value) {
  return (uint32_t)(mix_key(0u, 0u, value) &
                    (WAFEX_EXT_CACHE_PRESENCE_CAP - 1u));
}

static uint32_t presence_index2(uint64_t value) {
  return (uint32_t)(mix_key(0x517cc1b727220a95ull, 0x9e3779b97f4a7c15ull,
                            value) &
                    (WAFEX_EXT_CACHE_PRESENCE_CAP - 1u));
}

static uint64_t entry_va_start(const struct WafexExtCacheEntry *entry) {
  return entry->guest_pc & ~(WAFEX_EXT_CACHE_PAGE_SIZE - 1ull);
}

#define WAFEX_EXT_CACHE_PAGE1_DELTA_OFFSET 117u
#define WAFEX_EXT_CACHE_PAGE1_DELTA_MAX 0x7fffffll
#define WAFEX_EXT_CACHE_PAGE1_DELTA_MIN (-0x7fffffll)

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

// Reuses trailing alignment padding bytes [117..119] (after optional
// batch_role at 116) to store a signed 24-bit page delta (+/-32 GiB) with zero
// header/ABI change and sizeof(struct WafexExtCacheEntry) unchanged at 120 B.
static int page1_delta_from_bases(uint64_t p0, uint64_t p1,
                                  int32_t *out_delta) {
  if ((p0 & (WAFEX_EXT_CACHE_PAGE_SIZE - 1ull)) != 0u ||
      (p1 & (WAFEX_EXT_CACHE_PAGE_SIZE - 1ull)) != 0u || p0 == p1) {
    return 0;
  }
  int32_t delta = 0;
  if (p1 > p0) {
    uint64_t up = (p1 - p0) / WAFEX_EXT_CACHE_PAGE_SIZE;
    if (up > (uint64_t)WAFEX_EXT_CACHE_PAGE1_DELTA_MAX) {
      return 0;
    }
    delta = (int32_t)up;
  } else {
    uint64_t dn = (p0 - p1) / WAFEX_EXT_CACHE_PAGE_SIZE;
    if (dn > (uint64_t)(-WAFEX_EXT_CACHE_PAGE1_DELTA_MIN)) {
      return 0;
    }
    delta = -(int32_t)dn;
  }
  if (out_delta != 0) {
    *out_delta = delta;
  }
  return 1;
}

static void entry_set_page1_delta(struct WafexExtCacheEntry *entry,
                                  int32_t delta) {
  unsigned char *b =
      ((unsigned char *)entry) + WAFEX_EXT_CACHE_PAGE1_DELTA_OFFSET;
  uint32_t u = (uint32_t)delta;
  b[0] = (unsigned char)(u & 0xffu);
  b[1] = (unsigned char)((u >> 8) & 0xffu);
  b[2] = (unsigned char)((u >> 16) & 0xffu);
}

static int32_t entry_get_page1_delta(const struct WafexExtCacheEntry *entry) {
  const unsigned char *b =
      ((const unsigned char *)entry) + WAFEX_EXT_CACHE_PAGE1_DELTA_OFFSET;
  uint32_t u = (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16);
  if ((u & 0x800000u) != 0u) {
    u |= 0xff000000u;
  }
  return (int32_t)u;
}

static uint64_t entry_page_base(const struct WafexExtCacheEntry *entry,
                                uint32_t page) {
  const uint64_t p0 = entry_va_start(entry);
  if (page == 0u) {
    return p0;
  }
  if (page == 1u) {
    int32_t delta = entry_get_page1_delta(entry);
    if (delta == 0) {
      delta = 1;
    }
    if (delta >= 0) {
      return p0 + (uint64_t)delta * WAFEX_EXT_CACHE_PAGE_SIZE;
    }
    return p0 - (uint64_t)(-(int64_t)delta) * WAFEX_EXT_CACHE_PAGE_SIZE;
  }
  return p0 + (uint64_t)page * WAFEX_EXT_CACHE_PAGE_SIZE;
}

static void presence_add_at(uint8_t *presence, uint32_t idx) {
  uint8_t *count = &presence[idx];
  if (*count != 0xffu) {
    ++*count;
  }
}

static void presence_remove_at(uint8_t *presence, uint32_t idx) {
  uint8_t *count = &presence[idx];
  // Saturated counters are sticky until the next full flush. Decrementing
  // one would lose collision history and could create a false negative.
  if (*count != 0u && *count != 0xffu) {
    --*count;
  }
}

static void presence_add(uint8_t *presence, uint64_t value) {
  if (value == ~0ULL) {
    return;
  }
  presence_add_at(presence, presence_index(value));
}

static void presence_remove(uint8_t *presence, uint64_t value) {
  if (value == ~0ULL) {
    return;
  }
  presence_remove_at(presence, presence_index(value));
}

static void track_entry_presence(struct WafexExtCache *cache,
                                 const struct WafexExtCacheEntry *entry,
                                 int add) {
  uint32_t page = 0u;
  for (; page < entry->page_count && page < WAFEX_EXT_CACHE_MAX_PAGES;
       ++page) {
    uint64_t va = entry_page_base(entry, page);
    if (add) {
      presence_add(cache->va_presence, va);
      if (va != ~0ULL) {
        presence_add_at(cache->va_presence2, presence_index2(va));
      }
      presence_add(cache->pfn_presence, entry->phys_pfn[page]);
    } else {
      presence_remove(cache->va_presence, va);
      if (va != ~0ULL) {
        presence_remove_at(cache->va_presence2, presence_index2(va));
      }
      presence_remove(cache->pfn_presence, entry->phys_pfn[page]);
    }
  }
}

#if WAFEX_EXT_CACHE_PFN_IDX
static uint32_t pfn_idx_bucket(uint64_t pfn) {
  return (uint32_t)(mix_key(0u, 0u, pfn) &
                    (WAFEX_EXT_CACHE_PFN_IDX_BUCKETS - 1u));
}

static void pfn_idx_add_node(struct WafexExtCache *cache, uint32_t node,
                             uint64_t pfn) {
  if (pfn == ~0ULL) return;
  const uint32_t bucket = pfn_idx_bucket(pfn);
  const uint32_t head = cache->pfn_idx_head[bucket];
  cache->pfn_idx_prev[node] = 0u;
  cache->pfn_idx_next[node] = head;
  if (head != 0u) {
    cache->pfn_idx_prev[head - 1u] = node + 1u;
  }
  cache->pfn_idx_head[bucket] = node + 1u;
}

static void pfn_idx_remove_node(struct WafexExtCache *cache, uint32_t node,
                                uint64_t pfn) {
  if (pfn == ~0ULL) return;
  const uint32_t bucket = pfn_idx_bucket(pfn);
  const uint32_t prev = cache->pfn_idx_prev[node];
  const uint32_t next = cache->pfn_idx_next[node];
  if (prev != 0u) {
    cache->pfn_idx_next[prev - 1u] = next;
  } else if (cache->pfn_idx_head[bucket] == node + 1u) {
    cache->pfn_idx_head[bucket] = next;
  }
  if (next != 0u) {
    cache->pfn_idx_prev[next - 1u] = prev;
  }
  cache->pfn_idx_prev[node] = 0u;
  cache->pfn_idx_next[node] = 0u;
}

static void pfn_idx_add_entry(struct WafexExtCache *cache, uint32_t idx) {
  const struct WafexExtCacheEntry *entry = &cache->entries[idx];
  uint32_t page = 0u;
  for (; page < entry->page_count && page < WAFEX_EXT_CACHE_MAX_PAGES; ++page) {
    pfn_idx_add_node(cache, idx * WAFEX_EXT_CACHE_MAX_PAGES + page,
                     entry->phys_pfn[page]);
  }
}

static void pfn_idx_remove_entry(struct WafexExtCache *cache,
                                 const struct WafexExtCacheEntry *entry,
                                 uint32_t idx) {
  uint32_t page = 0u;
  for (; page < entry->page_count && page < WAFEX_EXT_CACHE_MAX_PAGES; ++page) {
    pfn_idx_remove_node(cache, idx * WAFEX_EXT_CACHE_MAX_PAGES + page,
                        entry->phys_pfn[page]);
  }
}
#endif

#if WAFEX_EXT_CACHE_VA_IDX
static uint32_t va_idx_bucket(uint64_t va_page) {
  return (uint32_t)(mix_key(0x517cc1b727220a95ull, 0u, va_page) &
                    (WAFEX_EXT_CACHE_VA_IDX_BUCKETS - 1u));
}

static void va_idx_add_node(struct WafexExtCache *cache, uint32_t node,
                            uint64_t va_page) {
  if (va_page == ~0ULL) return;
  const uint32_t bucket = va_idx_bucket(va_page);
  const uint32_t head = cache->va_idx_head[bucket];
  cache->va_idx_prev[node] = 0u;
  cache->va_idx_next[node] = head;
  if (head != 0u) {
    cache->va_idx_prev[head - 1u] = node + 1u;
  }
  cache->va_idx_head[bucket] = node + 1u;
}

static void va_idx_remove_node(struct WafexExtCache *cache, uint32_t node,
                               uint64_t va_page) {
  if (va_page == ~0ULL) return;
  const uint32_t bucket = va_idx_bucket(va_page);
  const uint32_t prev = cache->va_idx_prev[node];
  const uint32_t next = cache->va_idx_next[node];
  if (prev != 0u) {
    cache->va_idx_next[prev - 1u] = next;
  } else if (cache->va_idx_head[bucket] == node + 1u) {
    cache->va_idx_head[bucket] = next;
  }
  if (next != 0u) {
    cache->va_idx_prev[next - 1u] = prev;
  }
  cache->va_idx_prev[node] = 0u;
  cache->va_idx_next[node] = 0u;
}

static void va_idx_add_entry(struct WafexExtCache *cache, uint32_t idx) {
  const struct WafexExtCacheEntry *entry = &cache->entries[idx];
  uint32_t page = 0u;
  for (; page < entry->page_count && page < WAFEX_EXT_CACHE_MAX_PAGES; ++page) {
    va_idx_add_node(cache, idx * WAFEX_EXT_CACHE_MAX_PAGES + page,
                    entry_page_base(entry, page));
  }
}

static void va_idx_remove_entry(struct WafexExtCache *cache,
                                const struct WafexExtCacheEntry *entry,
                                uint32_t idx) {
  uint32_t page = 0u;
  for (; page < entry->page_count && page < WAFEX_EXT_CACHE_MAX_PAGES; ++page) {
    va_idx_remove_node(cache, idx * WAFEX_EXT_CACHE_MAX_PAGES + page,
                       entry_page_base(entry, page));
  }
}
#endif

static int pfn_presence_maybe_range(const struct WafexExtCache *cache,
                                    uint64_t start, uint64_t end) {
  uint64_t count = end - start;
  uint64_t pfn = start;
  if (count > WAFEX_EXT_CACHE_PRESENCE_PROBE_LIMIT) {
    return 1;
  }
  for (; pfn < end; ++pfn) {
    if (pfn != ~0ULL && cache->pfn_presence[presence_index(pfn)] != 0u) {
      return 1;
    }
  }
  return 0;
}

static int va_presence_maybe_range(const struct WafexExtCache *cache,
                                   uint64_t start, uint64_t end) {
  uint64_t first_page;
  uint64_t last_page;
  uint64_t page;
  if (end <= start) {
    return 0;
  }
  first_page = start & ~(WAFEX_EXT_CACHE_PAGE_SIZE - 1ull);
  last_page = (end - 1u) & ~(WAFEX_EXT_CACHE_PAGE_SIZE - 1ull);
  if (((last_page - first_page) / WAFEX_EXT_CACHE_PAGE_SIZE) + 1u >
      WAFEX_EXT_CACHE_PRESENCE_PROBE_LIMIT) {
    return 1;
  }
  for (page = first_page;; page += WAFEX_EXT_CACHE_PAGE_SIZE) {
    if (cache->va_presence[presence_index(page)] != 0u &&
        cache->va_presence2[presence_index2(page)] != 0u) {
      return 1;
    }
    if (page == last_page) {
      break;
    }
  }
  return 0;
}

static void bump_epoch(struct WafexExtCache *cache) {
  /* Single-writer contract: cache mutations are serialized by the caller;
   * release-semantic atomic RMW orders epoch publication ahead of any slot
   * retirement or release observed by inline/in-Wasm readers. */
  uint64_t next = __atomic_add_fetch(&cache->epoch, 1u, __ATOMIC_RELEASE);
  if ((uint32_t)next == 0u) {
    /* Match TailCache.h WafexBumpTailCacheEpoch(): never publish a 0 low-32
     * epoch word that inline WasmTailCache probes treat as empty/wiped. */
    next = __atomic_add_fetch(&cache->epoch, 1u, __ATOMIC_RELEASE);
  }
  if (cache->glue.bump_tail_epoch != 0) {
    cache->glue.bump_tail_epoch(cache->glue.user_data);
  }
}

static void flush_pending_releases(struct WafexExtCache *cache) {
  if (cache->pending_release_count == 0u) {
    return;
  }
  uint32_t released = 0u;
  if (cache->glue.release_batch != 0) {
    cache->glue.release_batch(cache->glue.user_data, cache->pending_release,
                              cache->pending_release_count, &released);
    cache->stats.release_batches += 1u;
    cache->stats.released_handles += released;
  }
  cache->pending_release_count = 0u;
}

static void queue_release(struct WafexExtCache *cache, uint64_t handle) {
  if (handle == 0u) {
    return;
  }
  cache->pending_release[cache->pending_release_count++] = handle;
  if (cache->pending_release_count >= WAFEX_EXT_CACHE_RELEASE_BATCH) {
    flush_pending_releases(cache);
  }
}

static int is_valid_slot(uint64_t table_slot) {
  return table_slot >= 1u && table_slot <= WAFEX_EXT_CACHE_UINT32_MAX;
}

static int entry_is_bound_current_as(const struct WafexExtCache *cache,
                                     uint32_t idx) {
  const struct WafexExtCacheEntry *e = &cache->entries[idx];
#if WAFEX_EXT_CACHE_AS_EPOCH
  return e->valid != 0u && e->bound_to_asid != 0u &&
         cache->entry_as_epoch[idx] == cache->as_epoch;
#else
  return e->valid != 0u && e->bound_to_asid != 0u;
#endif
}

static void hash_insert_existing(struct WafexExtCache *cache, uint32_t idx) {
  const struct WafexExtCacheEntry *e = &cache->entries[idx];
  const uint32_t mask = (uint32_t)(WAFEX_EXT_CACHE_HASH_CAP - 1u);
  uint32_t pos = (uint32_t)(mix_key(e->as_id, e->mode, e->guest_pc) & mask);
  uint32_t first_tombstone = WAFEX_EXT_CACHE_TOMBSTONE;
  uint32_t step = 0u;
  if (!entry_is_bound_current_as(cache, idx)) return;
  for (; step < WAFEX_EXT_CACHE_HASH_CAP; ++step) {
    uint32_t cur = cache->hash[pos];
#if WAFEX_EXT_CACHE_AS_EPOCH
    if (cur == WAFEX_EXT_CACHE_EMPTY ||
        cache->hash_as_epoch[pos] != cache->as_epoch) {
      if (first_tombstone != WAFEX_EXT_CACHE_TOMBSTONE) {
        cache->hash[first_tombstone] = idx + 1u;
        cache->hash_as_epoch[first_tombstone] = cache->as_epoch;
        if (cache->tombstones > 0u) {
          cache->tombstones -= 1u;
        }
      } else {
        cache->hash[pos] = idx + 1u;
        cache->hash_as_epoch[pos] = cache->as_epoch;
      }
      return;
    }
#else
    if (cur == WAFEX_EXT_CACHE_EMPTY) {
      if (first_tombstone != WAFEX_EXT_CACHE_TOMBSTONE) {
        cache->hash[first_tombstone] = idx + 1u;
        if (cache->tombstones > 0u) {
          cache->tombstones -= 1u;
        }
      } else {
        cache->hash[pos] = idx + 1u;
      }
      return;
    }
#endif
    if (cur == WAFEX_EXT_CACHE_TOMBSTONE &&
        first_tombstone == WAFEX_EXT_CACHE_TOMBSTONE) {
      first_tombstone = pos;
    }
    pos = (pos + 1u) & mask;
  }
}

static void hash_rebuild(struct WafexExtCache *cache) {
  uint32_t i = 0u;
  zero_u32_array(cache->hash, WAFEX_EXT_CACHE_HASH_CAP);
#if WAFEX_EXT_CACHE_AS_EPOCH
  zero_u32_array(cache->hash_as_epoch, WAFEX_EXT_CACHE_HASH_CAP);
#endif
  cache->tombstones = 0u;
  const uint32_t hi = cache->active_hi <= WAFEX_EXT_CACHE_CAP
                          ? cache->active_hi
                          : WAFEX_EXT_CACHE_CAP;
  for (; i < hi; ++i) {
    if (entry_is_bound_current_as(cache, i)) {
      hash_insert_existing(cache, i);
    }
  }
}

static int hash_find_pos(const struct WafexExtCache *cache, uint64_t as_id,
                         uint64_t mode, uint64_t guest_pc,
                         uint32_t *out_entry_idx, uint32_t *out_hash_pos) {
#if defined(WAFEX_EXT_CACHE_TEST_LOOKUP_PROBES)
  WafexExtCacheTestHashProbeCount += 1u;
#endif
  const uint32_t mask = (uint32_t)(WAFEX_EXT_CACHE_HASH_CAP - 1u);
  uint32_t pos = (uint32_t)(mix_key(as_id, mode, guest_pc) & mask);
  uint32_t step = 0u;
  for (; step < WAFEX_EXT_CACHE_HASH_CAP; ++step) {
    uint32_t cur = cache->hash[pos];
#if WAFEX_EXT_CACHE_AS_EPOCH
    if (cur == WAFEX_EXT_CACHE_EMPTY ||
        cache->hash_as_epoch[pos] != cache->as_epoch) {
      return 0;
    }
#else
    if (cur == WAFEX_EXT_CACHE_EMPTY) {
      return 0;
    }
#endif
    if (cur != WAFEX_EXT_CACHE_TOMBSTONE) {
      uint32_t idx = cur - 1u;
      const struct WafexExtCacheEntry *e = &cache->entries[idx];
      if (entry_is_bound_current_as(cache, idx) &&
          e->as_id == as_id && e->mode == mode &&
          e->guest_pc == guest_pc) {
        if (out_entry_idx != 0) {
          *out_entry_idx = idx;
        }
        if (out_hash_pos != 0) {
          *out_hash_pos = pos;
        }
        return 1;
      }
    }
    pos = (pos + 1u) & mask;
  }
  return 0;
}

static int entry_is_ro_reusable(const struct WafexExtCacheEntry *entry) {
  if (entry->valid == 0u || entry->writable != 0u ||
      entry->page_count == 0u || entry->page_count > WAFEX_EXT_CACHE_MAX_PAGES ||
      entry->source_hash_valid == 0u || entry->source_len == 0u) {
    return 0;
  }
  // C3 W147: any 2-page entry whose source_fingerprint() window does not
  // extend onto page 1 (non-contiguous branch-trace OR contiguous delta==1
  // branch-trace with page-0-only source_len) lacks page-1 content coverage;
  // exclude it from RO PFN rebind so a page-2-only mutation across
  // switch_address_space() can never falsely rebind.
  if (entry->page_count > 1u) {
    if (entry->source_hash_valid != WAFEX_EXT_CACHE_SOURCE_HASH_2PAGE) {
      int32_t d = entry_get_page1_delta(entry);
      if ((d != 0 && d != 1) ||
          ((entry->guest_pc & (WAFEX_EXT_CACHE_PAGE_SIZE - 1ull)) +
           (uint64_t)entry->source_len) <= WAFEX_EXT_CACHE_PAGE_SIZE) {
        return 0;
      }
    }
  }
  for (uint32_t p = 0u; p < entry->page_count; ++p) {
    if (entry->phys_pfn[p] == ~0ULL) {
      return 0;
    }
  }
  return 1;
}

#if WAFEX_EXT_CACHE_AS_EPOCH
// C2 W125: track non-RO entry indices in non_ro_ring without letting transient
// retired/evicted slots prematurely trigger non_ro_overflow (which forces
// switch_address_space() out of O(non_ro_active) into an O(active_hi) scan).
// Zero ABI/struct changes; zero .data/.bss; preserves C3 W147 2-page safety.
static void non_ro_ring_record(struct WafexExtCache *cache, uint32_t idx) {
  cache->non_ro_active += 1u;
  if (cache->non_ro_overflow != 0u) {
    return;
  }
  if (cache->non_ro_len < WAFEX_EXT_CACHE_NON_RO_RING_CAP) {
    cache->non_ro_ring[cache->non_ro_len++] = idx;
    return;
  }
  uint32_t w = 0u;
  for (uint32_t r = 0u; r < cache->non_ro_len; ++r) {
    const uint32_t s = cache->non_ro_ring[r];
    if (s < WAFEX_EXT_CACHE_CAP && cache->entries[s].valid != 0u &&
        !entry_is_ro_reusable(&cache->entries[s])) {
      cache->non_ro_ring[w++] = s;
    }
  }
  cache->non_ro_len = w;
  if (cache->non_ro_len < WAFEX_EXT_CACHE_NON_RO_RING_CAP) {
    cache->non_ro_ring[cache->non_ro_len++] = idx;
  } else {
    cache->non_ro_overflow = 1u;
  }
}
#endif

static int pfn_key_matches_entry(const struct WafexExtCacheEntry *entry,
                                 uint64_t phys_pfn0, uint64_t phys_pfn1,
                                 uint64_t guest_pc, uint64_t mode) {
  const uint64_t entry_pfn1 = entry->page_count > 1u ? entry->phys_pfn[1] : 0u;
  return entry->phys_pfn[0] == phys_pfn0 && entry_pfn1 == phys_pfn1 &&
         entry->guest_pc == guest_pc &&
         entry->mode == mode;
}

static void pfn_hash_insert_existing(struct WafexExtCache *cache,
                                     uint32_t entry_index) {
  const struct WafexExtCacheEntry *entry = &cache->entries[entry_index];
  const uint32_t mask = (uint32_t)(WAFEX_EXT_CACHE_PFN_HASH_CAP - 1u);
  uint32_t pos;
  uint32_t first_tombstone = WAFEX_EXT_CACHE_TOMBSTONE;
  uint32_t step = 0u;
  if (!entry_is_ro_reusable(entry)) return;
  pos = (uint32_t)(pfn_key_hash(entry->phys_pfn[0],
                               entry->page_count > 1u ? entry->phys_pfn[1] : 0u,
                               entry->guest_pc, entry->mode) & mask);
  for (; step < WAFEX_EXT_CACHE_PFN_HASH_CAP; ++step) {
    const uint32_t cur = cache->pfn_hash[pos];
    if (cur == WAFEX_EXT_CACHE_EMPTY) {
      const uint32_t insert_pos = first_tombstone != WAFEX_EXT_CACHE_TOMBSTONE
                                      ? first_tombstone
                                      : pos;
      cache->pfn_hash[insert_pos] = entry_index + 1u;
      if (insert_pos == first_tombstone && cache->pfn_tombstones != 0u) {
        --cache->pfn_tombstones;
      }
      return;
    }
    if (cur == WAFEX_EXT_CACHE_TOMBSTONE) {
      if (first_tombstone == WAFEX_EXT_CACHE_TOMBSTONE) first_tombstone = pos;
    } else if (cur - 1u == entry_index) {
      return;
    }
    pos = (pos + 1u) & mask;
  }
  if (first_tombstone != WAFEX_EXT_CACHE_TOMBSTONE) {
    cache->pfn_hash[first_tombstone] = entry_index + 1u;
    if (cache->pfn_tombstones != 0u) --cache->pfn_tombstones;
  }
}

static void pfn_hash_remove_entry(struct WafexExtCache *cache,
                                  const struct WafexExtCacheEntry *entry,
                                  uint32_t entry_index) {
  const uint32_t mask = (uint32_t)(WAFEX_EXT_CACHE_PFN_HASH_CAP - 1u);
  uint32_t pos;
  uint32_t step = 0u;
  if (!entry_is_ro_reusable(entry)) return;
  pos = (uint32_t)(pfn_key_hash(entry->phys_pfn[0],
                               entry->page_count > 1u ? entry->phys_pfn[1] : 0u,
                               entry->guest_pc, entry->mode) & mask);
  for (; step < WAFEX_EXT_CACHE_PFN_HASH_CAP; ++step) {
    const uint32_t cur = cache->pfn_hash[pos];
    if (cur == WAFEX_EXT_CACHE_EMPTY) return;
    if (cur == entry_index + 1u) {
      cache->pfn_hash[pos] = WAFEX_EXT_CACHE_TOMBSTONE;
      ++cache->pfn_tombstones;
      return;
    }
    pos = (pos + 1u) & mask;
  }
}

static void pfn_hash_rebuild(struct WafexExtCache *cache) {
  uint32_t i = 0u;
  zero_u32_array(cache->pfn_hash, WAFEX_EXT_CACHE_PFN_HASH_CAP);
  cache->pfn_tombstones = 0u;
  const uint32_t hi = cache->active_hi <= WAFEX_EXT_CACHE_CAP
                          ? cache->active_hi
                          : WAFEX_EXT_CACHE_CAP;
  for (; i < hi; ++i) {
    pfn_hash_insert_existing(cache, i);
  }
}

static void maybe_rebuild_pfn_hash(struct WafexExtCache *cache) {
  if (cache->pfn_tombstones >= WAFEX_EXT_CACHE_PFN_HASH_CAP / 4u) {
    pfn_hash_rebuild(cache);
  }
}

static void hash_remove_entry(struct WafexExtCache *cache,
                              const struct WafexExtCacheEntry *entry,
                              uint32_t entry_index) {
  uint32_t found_index = 0u;
  uint32_t position = 0u;
  if (hash_find_pos(cache, entry->as_id, entry->mode, entry->guest_pc,
                    &found_index, &position) && found_index == entry_index) {
    cache->hash[position] = WAFEX_EXT_CACHE_TOMBSTONE;
    ++cache->tombstones;
  }
}

static void invalidate_l1(struct WafexExtCache *cache) {
  if (cache->l1_generation == UINT64_MAX) {
    zero_bytes(cache->l1, sizeof(cache->l1));
    cache->l1_generation = 1u;
  } else {
    ++cache->l1_generation;
    if (cache->l1_generation == 0u) {
      cache->l1_generation = 1u;
    }
  }
}

static inline uint32_t l1_index(uint64_t as_id, uint64_t mode,
                                uint64_t guest_pc) {
  const uint32_t set_count =
      (uint32_t)(WAFEX_EXT_CACHE_L1_CAP / WAFEX_EXT_CACHE_L1_WAYS);
  const uint32_t mask = set_count - 1u;
  uint32_t index = (uint32_t)as_id * 0x9e3779b1u ^
                   (uint32_t)(as_id >> 32) ^
                   (uint32_t)mode * 0x85ebca6bu ^
                   (uint32_t)(mode >> 32) ^
                   (uint32_t)(guest_pc >> 4) * 0xc2b2ae35u ^
                   (uint32_t)(guest_pc >> 32);
  index ^= index >> 16;
  index *= 0x7feb352du;
  index ^= index >> 15;
  return index & mask;
}

static inline uint32_t l1_line_index(uint32_t set, uint32_t way) {
  return set * WAFEX_EXT_CACHE_L1_WAYS + way;
}

// Packed register-only L1 lookup (C1 W129): returns 0 on miss, or
// ((uint64_t)entry_index + 1u) | ((uint64_t)way << 32) on hit — eliminating
// out-pointer stack frames on hot WafexExtCacheLookupBlock L1 hits.
static inline uint64_t l1_find_packed(const struct WafexExtCache *cache,
                                      uint64_t as_id, uint64_t mode,
                                      uint64_t guest_pc) {
#if defined(WAFEX_EXT_CACHE_TEST_LOOKUP_PROBES)
  WafexExtCacheTestL1ProbeCount += 1u;
#endif
  const uint32_t set = l1_index(as_id, mode, guest_pc);
  uint32_t way = 0u;
  for (; way < WAFEX_EXT_CACHE_L1_WAYS; ++way) {
    const struct WafexExtCacheL1Entry *line =
        &cache->l1[l1_line_index(set, way)];
    if (line->valid == 0u || line->generation != cache->l1_generation ||
        line->as_id != as_id || line->mode != mode ||
        line->guest_pc != guest_pc ||
        line->entry_index >= WAFEX_EXT_CACHE_CAP) {
      continue;
    }
    const struct WafexExtCacheEntry *entry =
        &cache->entries[line->entry_index];
    if (!entry_is_bound_current_as(cache, line->entry_index) ||
        entry->as_id != as_id || entry->mode != mode ||
        entry->guest_pc != guest_pc) {
      continue;
    }
    return ((uint64_t)line->entry_index + 1ull) | ((uint64_t)way << 32);
  }
  return 0ull;
}

static inline int l1_find(const struct WafexExtCache *cache, uint64_t as_id,
                          uint64_t mode, uint64_t guest_pc,
                          uint32_t *out_entry_idx, uint32_t *out_way) {
  const uint64_t packed = l1_find_packed(cache, as_id, mode, guest_pc);
  if (packed == 0ull) {
    return 0;
  }
  if (out_entry_idx != 0) {
    *out_entry_idx = (uint32_t)(packed - 1ull);
  }
  if (out_way != 0) {
    *out_way = (uint32_t)(packed >> 32);
  }
  return 1;
}

static inline void clear_prepared_source(struct WafexExtCachePrepared *p) {
  p->proven_hash_len = 0u;
  p->source_hash_valid = 0u;
  p->source_hash_lo = 0u;
  p->source_hash_hi = 0u;
  p->source_ptr = 0;
  p->source_invalidation_serial = 0u;
  p->source_hash_from_lookup = 0u;
}

static inline void l1_insert(struct WafexExtCache *cache, uint32_t entry_idx) {
  const struct WafexExtCacheEntry *entry = &cache->entries[entry_idx];
  const uint32_t set =
      l1_index(entry->as_id, entry->mode, entry->guest_pc);
  uint32_t way = 0u;
  for (; way < WAFEX_EXT_CACHE_L1_WAYS; ++way) {
    const struct WafexExtCacheL1Entry *candidate =
        &cache->l1[l1_line_index(set, way)];
    if (candidate->valid == 0u ||
        candidate->generation != cache->l1_generation ||
        candidate->entry_index >= WAFEX_EXT_CACHE_CAP) {
      break;
    }
    if (candidate->entry_index == entry_idx &&
        candidate->as_id == entry->as_id && candidate->mode == entry->mode &&
        candidate->guest_pc == entry->guest_pc) {
      break;
    }
  }
  if (way == WAFEX_EXT_CACHE_L1_WAYS) {
#if WAFEX_EXT_CACHE_L1_WAYS == 2u
    way = cache->l1_mru[set] == 0u ? 1u : 0u;
#else
    way = 0u;
#endif
  }
  struct WafexExtCacheL1Entry *line =
      &cache->l1[l1_line_index(set, way)];
  line->as_id = entry->as_id;
  line->mode = entry->mode;
  line->guest_pc = entry->guest_pc;
  line->generation = cache->l1_generation;
  line->entry_index = entry_idx;
  line->valid = 1u;
#if WAFEX_EXT_CACHE_L1_WAYS == 2u
  cache->l1_mru[set] = (uint8_t)way;
#endif
}

static inline void invalidate_l1_entry(struct WafexExtCache *cache,
                                       const struct WafexExtCacheEntry *entry,
                                       uint32_t entry_idx) {
  const uint32_t set =
      l1_index(entry->as_id, entry->mode, entry->guest_pc);
  uint32_t way = 0u;
  for (; way < WAFEX_EXT_CACHE_L1_WAYS; ++way) {
    struct WafexExtCacheL1Entry *line =
        &cache->l1[l1_line_index(set, way)];
    if (line->valid != 0u && line->generation == cache->l1_generation &&
        line->entry_index == entry_idx && line->as_id == entry->as_id &&
        line->mode == entry->mode && line->guest_pc == entry->guest_pc) {
      line->valid = 0u;
    }
  }
}

#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
static int advance_chain_epoch(struct WafexExtCache *cache) {
  if (cache->chain_epoch == UINT64_MAX) {
    cache->chain_enabled = 0u;
    return 0;
  }
  ++cache->chain_epoch;
  return 1;
}

static void clear_direct_link(struct WafexExtCache *cache, uint32_t idx) {
  struct WafexExtCacheDirectLink *link = &cache->direct_links[idx];
  if (link->valid == 0u) {
    return;
  }
  if (link->tail_cache_slot != 0) {
    *link->tail_cache_slot = 0u;
  }
  zero_bytes(link, sizeof(*link));
  if (cache->active_links > 0u) {
    --cache->active_links;
  }
}

static void clear_all_direct_links(struct WafexExtCache *cache) {
  uint32_t i = 0u;
  for (; i < WAFEX_EXT_CACHE_CHAIN_CAP; ++i) {
    clear_direct_link(cache, i);
  }
  cache->active_links = 0u;
  cache->stats.active_links = 0u;
}

static void invalidate_direct_links_for_entry(
    struct WafexExtCache *cache, uint64_t handle, uint64_t table_slot) {
  uint32_t i = 0u;
  if (cache->chain_enabled == 0u) {
    return;
  }
  if (!advance_chain_epoch(cache)) {
    clear_all_direct_links(cache);
    return;
  }
  if (cache->active_links == 0u) {
    return;
  }
  for (; i < WAFEX_EXT_CACHE_CHAIN_CAP; ++i) {
    const struct WafexExtCacheDirectLink *link = &cache->direct_links[i];
    if (link->valid != 0u &&
        ((link->from_handle == handle &&
          link->from_table_slot == (uint32_t)table_slot) ||
         (link->target_handle == handle &&
          link->target_table_slot == (uint32_t)table_slot))) {
      clear_direct_link(cache, i);
    }
  }
  cache->stats.active_links = cache->active_links;
}

static int entry_matches_handle_slot(const struct WafexExtCache *cache,
                                     uint32_t entry_index, uint64_t handle,
                                     uint64_t table_slot) {
  const struct WafexExtCacheEntry *entry;
  if (entry_index >= WAFEX_EXT_CACHE_CAP || handle == 0u ||
      !is_valid_slot(table_slot)) {
    return 0;
  }
  entry = &cache->entries[entry_index];
  return entry_is_bound_current_as(cache, entry_index) &&
         entry->handle == handle &&
         entry->table_slot == table_slot;
}

static int find_live_handle_slot_index(const struct WafexExtCache *cache,
                                       uint64_t handle, uint64_t table_slot,
                                       uint32_t *out_entry_index) {
  uint32_t i = 0u;
  if (handle == 0u || !is_valid_slot(table_slot)) {
    return 0;
  }
  if (WafexExtCacheChainFindEntry(cache, handle, table_slot,
                                  out_entry_index)) {
    return 1;
  }
  for (; i < WAFEX_EXT_CACHE_CAP; ++i) {
    const struct WafexExtCacheEntry *entry = &cache->entries[i];
    if (entry->valid != 0u && entry->handle == handle &&
        entry->table_slot == table_slot) {
      if (out_entry_index != 0) {
        *out_entry_index = i;
      }
      return 1;
    }
  }
  return 0;
}

static void invalidate_direct_link(struct WafexExtCache *cache, uint32_t idx) {
  if (cache->chain_enabled == 0u) {
    clear_direct_link(cache, idx);
    cache->stats.active_links = cache->active_links;
    return;
  }
  if (!advance_chain_epoch(cache)) {
    clear_all_direct_links(cache);
    return;
  }
  clear_direct_link(cache, idx);
  cache->stats.active_links = cache->active_links;
}

static void reject_registered_link_slot(struct WafexExtCache *cache,
                                        uint32_t *tail_cache_slot) {
  uint32_t i = 0u;
  for (; i < WAFEX_EXT_CACHE_CHAIN_CAP; ++i) {
    if (cache->direct_links[i].valid != 0u &&
        cache->direct_links[i].tail_cache_slot == tail_cache_slot) {
      invalidate_direct_link(cache, i);
      return;
    }
  }
  *tail_cache_slot = 0u;
}

static void bump_chain_epoch_for_invalidation(struct WafexExtCache *cache) {
  if (cache->chain_enabled != 0u && !advance_chain_epoch(cache)) {
    clear_all_direct_links(cache);
  }
}
#endif

#if WAFEX_EXT_CACHE_FRAME_PFN
static uint32_t frame_cert_set(uint64_t pfn, uint64_t mode, uint64_t pc) {
  return (uint32_t)(mix_key(pfn, mode, pc & (WAFEX_EXT_CACHE_PAGE_SIZE - 1ull)) &
                    (WAFEX_EXT_CACHE_FRAME_SETS - 1u));
}

// A full handle bucket rejects new certificates; it never evicts a live
// module. This directory is only for prompt removal on external release.
static uint32_t *frame_handle_way(struct WafexExtCache *cache, uint64_t handle) {
  const uint32_t set = (uint32_t)(mix_key(handle, 0u, 0u) &
                                  (WAFEX_EXT_CACHE_FRAME_HANDLE_SETS - 1u));
  uint32_t *empty = 0;
  for (uint32_t way = 0u; way < WAFEX_EXT_CACHE_FRAME_HANDLE_WAYS; ++way) {
    uint32_t *slot = &cache->frame_handles[set][way];
    if (*slot == 0u) {
      if (empty == 0) empty = slot;
    } else if (*slot <= WAFEX_EXT_CACHE_FRAME_SETS * WAFEX_EXT_CACHE_FRAME_WAYS) {
      const uint32_t n = *slot - 1u;
      if (cache->frame_certs[n / WAFEX_EXT_CACHE_FRAME_WAYS]
                            [n % WAFEX_EXT_CACHE_FRAME_WAYS].handle == handle)
        return slot;
    }
  }
  return empty;
}

static void frame_cert_erase(struct WafexExtCache *cache,
                             struct WafexExtCacheFrameCert *cert) {
  if (cert->handle == 0u) return;
  uint32_t *slot = frame_handle_way(cache, cert->handle);
  if (slot != 0) *slot = 0u;
  zero_bytes(cert, sizeof(*cert));
  if (cache->frame_cert_count != 0u) --cache->frame_cert_count;
}

static void frame_cert_drop(struct WafexExtCache *cache, uint32_t idx) {
  const struct WafexExtCacheEntry *e = &cache->entries[idx];
  const uint32_t set = frame_cert_set(e->phys_pfn[0], e->mode, e->guest_pc);
  for (uint32_t way = 0u; way < WAFEX_EXT_CACHE_FRAME_WAYS; ++way) {
    struct WafexExtCacheFrameCert *cert = &cache->frame_certs[set][way];
    if (cert->handle != 0u && cert->entry_index == idx)
      frame_cert_erase(cache, cert);
  }
}
#endif

int WafexExtCacheCertifyFrameRelative(
    struct WafexExtCache *cache, uint64_t as_id, uint64_t mode,
    uint64_t guest_pc, uint64_t handle, uint64_t table_slot,
    const unsigned char *source, unsigned source_length) {
#if WAFEX_EXT_CACHE_FRAME_PFN
  uint32_t idx = 0u;
  if (cache == 0 || cache->enabled == 0u || source == 0 || handle == 0u ||
      !is_valid_slot(table_slot) || !guest_pc || guest_pc >= (1ULL << 47) ||
      source_length == 0u ||
      source_length > WAFEX_EXT_CACHE_FRAME_SOURCE_MAX ||
      (guest_pc & (WAFEX_EXT_CACHE_PAGE_SIZE - 1ull)) + source_length >
          WAFEX_EXT_CACHE_PAGE_SIZE ||
      !hash_find_pos(cache, as_id, mode, guest_pc, &idx, 0) ||
      !entry_is_bound_current_as(cache, idx)) return 0;
  const struct WafexExtCacheEntry *e = &cache->entries[idx];
  if (!entry_is_ro_reusable(e) || !cache->frame_state[idx].ro || !cache->frame_state[idx].fresh ||
      e->page_count != 1u ||
      e->phys_pfn[0] == ~0ull || e->handle != handle ||
      e->table_slot != table_slot || e->fn == 0 ||
      e->source_hash_valid != 1u || e->source_len != source_length) return 0;
#if WAFEX_EXT_CACHE_BATCH_GROUPS
  if (cache->batch_next[idx] != 0u ||
      e->batch_role != WAFEX_EXT_CACHE_BATCH_ROLE_SINGLE) return 0;
#endif
  // This is a consistency check, not a proof of source identity. The trusted
  // caller supplies the exact compiler input. Reuse below compares all bytes.
  const uint32_t hash_length = e->hash_len != 0u ? e->hash_len : e->source_len;
  uint64_t lo = 0u, hi = 0u;
  if (hash_length > source_length) return 0;
  source_fingerprint(source, hash_length, &lo, &hi);
  if (lo != e->source_hash_lo || hi != e->source_hash_hi) return 0;

  // Snapshot before erasing any old record; the caller must keep the input
  // stable throughout this call. Only this private copy survives.
  unsigned char saved[WAFEX_EXT_CACHE_FRAME_SOURCE_MAX];
  for (uint32_t i = 0u; i < source_length; ++i) saved[i] = source[i];
  frame_cert_drop(cache, idx);
  uint32_t *handle_way = frame_handle_way(cache, handle);
  if (handle_way == 0 || *handle_way != 0u) return 0;
  const uint32_t set = frame_cert_set(e->phys_pfn[0], mode, guest_pc);
  struct WafexExtCacheFrameCert *ways = cache->frame_certs[set];
  uint32_t way = 0u;
  while (way < WAFEX_EXT_CACHE_FRAME_WAYS && ways[way].handle != 0u) ++way;
  if (way == WAFEX_EXT_CACHE_FRAME_WAYS) {
    way = (uint32_t)((handle ^ table_slot) & (WAFEX_EXT_CACHE_FRAME_WAYS - 1u));
    frame_cert_erase(cache, &ways[way]);
    ++cache->frame_cert_evictions;
  }
  struct WafexExtCacheFrameCert *cert = &ways[way];
  cert->entry_index = idx;
  cert->table_slot = table_slot;
  cert->source_length = source_length;
  for (uint32_t i = 0u; i < source_length; ++i) cert->source[i] = saved[i];
  cert->handle = handle;
  *handle_way = set * WAFEX_EXT_CACHE_FRAME_WAYS + way + 1u;
  cache->frame_state[idx].fresh = 0u;
  ++cache->frame_cert_count;
  ++cache->frame_cert_admissions;
  return 1;
#else
  (void)cache; (void)as_id; (void)mode; (void)guest_pc; (void)handle;
  (void)table_slot; (void)source; (void)source_length;
  return 0;
#endif
}

#if WAFEX_EXT_CACHE_BATCH_GROUPS
static void retire_entry_unlink_only(struct WafexExtCache *cache, uint32_t idx,
                                     uint32_t hash_pos, int has_hash_pos) {
  struct WafexExtCacheEntry *e = &cache->entries[idx];
#if WAFEX_EXT_CACHE_FRAME_PFN
  frame_cert_drop(cache, idx);
#endif
  invalidate_l1_entry(cache, e, idx);
  track_entry_presence(cache, e, 0);
#if WAFEX_EXT_CACHE_PFN_IDX
  pfn_idx_remove_entry(cache, e, idx);
#endif
#if WAFEX_EXT_CACHE_VA_IDX
  va_idx_remove_entry(cache, e, idx);
#endif
#if WAFEX_EXT_CACHE_AS_EPOCH
  if (!entry_is_ro_reusable(e) && cache->non_ro_active > 0u) {
    cache->non_ro_active -= 1u;
  }
#endif
  pfn_hash_remove_entry(cache, e, idx);
  if (has_hash_pos) {
    cache->hash[hash_pos] = WAFEX_EXT_CACHE_TOMBSTONE;
    cache->tombstones += 1u;
  } else {
    uint32_t found_idx = 0u, found_pos = 0u;
    if (hash_find_pos(cache, e->as_id, e->mode, e->guest_pc, &found_idx,
                      &found_pos) &&
        found_idx == idx) {
      cache->hash[found_pos] = WAFEX_EXT_CACHE_TOMBSTONE;
      cache->tombstones += 1u;
    }
  }
#if WAFEX_EXT_CACHE_AS_EPOCH
  cache->entry_as_epoch[idx] = 0u;
#endif
  e->valid = 0u;
  e->ref_bit = 0u;
  e->handle = 0u;
  e->table_slot = 0u;
  e->fn = 0;
  entry_set_page1_delta(e, 0);
  e->batch_role = WAFEX_EXT_CACHE_BATCH_ROLE_SINGLE;
  if (cache->batch_next[idx] != 0u && cache->batch_active > 0u) {
    cache->batch_active -= 1u;
  }
  cache->batch_next[idx] = 0u;
  if (cache->active > 0u) {
    cache->active -= 1u;
  }
  cache->stats.active = cache->active;
  cache->clock_hand = idx;
}

static uint32_t retire_entry_group_impl(struct WafexExtCache *cache,
                                        uint32_t seed_idx, uint32_t hash_pos,
                                        int has_hash_pos) {
  struct WafexExtCacheEntry *seed = &cache->entries[seed_idx];
  if (seed->valid == 0u) return 0u;
  const uint64_t handle = seed->handle;
  uint32_t siblings[WAFEX_EXT_CACHE_BATCH_MAX];
  uint32_t n = 0u, cur = seed_idx;
  do {
    siblings[n++] = cur;
    uint32_t nxt = cache->batch_next[cur];
    if (nxt == 0u || nxt > WAFEX_EXT_CACHE_CAP) break;
    cur = nxt - 1u;
  } while (cur != seed_idx && n < WAFEX_EXT_CACHE_BATCH_MAX &&
           cache->entries[cur].valid != 0u &&
           cache->entries[cur].handle == handle);
#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
  for (uint32_t i = 0u; i < n; ++i) {
    const struct WafexExtCacheEntry *se = &cache->entries[siblings[i]];
    invalidate_direct_links_for_entry(cache, se->handle, se->table_slot);
  }
#endif
  bump_epoch(cache);
  for (uint32_t i = 0u; i < n; ++i) {
    const uint32_t sidx = siblings[i];
    retire_entry_unlink_only(cache, sidx, sidx == seed_idx ? hash_pos : 0u,
                             sidx == seed_idx ? has_hash_pos : 0);
  }
  queue_release(cache, handle);
  maybe_rebuild_pfn_hash(cache);
  return n;
}
#endif

static void retire_entry(struct WafexExtCache *cache, uint32_t idx,
                         uint32_t hash_pos, int has_hash_pos) {
#if WAFEX_EXT_CACHE_BATCH_GROUPS
  if (cache->batch_next[idx] != 0u) {
    (void)retire_entry_group_impl(cache, idx, hash_pos, has_hash_pos);
    return;
  }
#endif
  struct WafexExtCacheEntry *e = &cache->entries[idx];
  if (e->valid == 0u) {
    return;
  }
#if WAFEX_EXT_CACHE_FRAME_PFN
  frame_cert_drop(cache, idx);
#endif
  // Clear only this entry's matching L1 way. Unrelated hot blocks remain
  // warm across range and physical-PFN invalidation.
  invalidate_l1_entry(cache, e, idx);
  track_entry_presence(cache, e, 0);
#if WAFEX_EXT_CACHE_PFN_IDX
  pfn_idx_remove_entry(cache, e, idx);
#endif
#if WAFEX_EXT_CACHE_VA_IDX
  va_idx_remove_entry(cache, e, idx);
#endif
#if WAFEX_EXT_CACHE_AS_EPOCH
  if (!entry_is_ro_reusable(e) && cache->non_ro_active > 0u) {
    cache->non_ro_active -= 1u;
  }
#endif
  pfn_hash_remove_entry(cache, e, idx);
  // Clear incoming and outgoing direct links before epoch publication,
  // retirement, or any external slot release/reuse can occur.
#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
  invalidate_direct_links_for_entry(cache, e->handle, e->table_slot);
#endif
  // Always bump tail-chaining epoch BEFORE retiring or reusing a slot.
  bump_epoch(cache);
  if (has_hash_pos) {
    cache->hash[hash_pos] = WAFEX_EXT_CACHE_TOMBSTONE;
    cache->tombstones += 1u;
  } else {
    uint32_t found_idx = 0u;
    uint32_t found_pos = 0u;
    if (hash_find_pos(cache, e->as_id, e->mode, e->guest_pc, &found_idx,
                      &found_pos) &&
        found_idx == idx) {
      cache->hash[found_pos] = WAFEX_EXT_CACHE_TOMBSTONE;
      cache->tombstones += 1u;
    }
  }
#if WAFEX_EXT_CACHE_AS_EPOCH
  // Must clear entry_as_epoch AFTER hash_find_pos() removes idx from hash[];
  // clearing it earlier caused entry_is_bound_current_as() to return 0 and
  // leak every evicted/invalidated hash[] slot until the table filled with
  // orphans (O(HASH_CAP) per lookup/insert).
  cache->entry_as_epoch[idx] = 0u;
#endif
  uint64_t handle = e->handle;
  e->valid = 0u;
  e->ref_bit = 0u;
  e->handle = 0u;
  e->table_slot = 0u;
  e->fn = 0;
  entry_set_page1_delta(e, 0);
#if WAFEX_EXT_CACHE_BATCH_GROUPS
  e->batch_role = WAFEX_EXT_CACHE_BATCH_ROLE_SINGLE;
  if (cache->batch_next[idx] != 0u && cache->batch_active > 0u) {
    cache->batch_active -= 1u;
  }
  cache->batch_next[idx] = 0u;
#endif
  if (cache->active > 0u) {
    cache->active -= 1u;
  }
  cache->stats.active = cache->active;
  // Reuse the CLOCK cursor as a free-slot hint after retirement. Entry
  // identity, generation, and release ordering stay unchanged; the next
  // allocation begins at this hole before applying the usual CLOCK rules.
  cache->clock_hand = idx;
  queue_release(cache, handle);
  maybe_rebuild_pfn_hash(cache);
}

static void maybe_rebuild_hash(struct WafexExtCache *cache) {
  if (cache->tombstones >= (WAFEX_EXT_CACHE_HASH_CAP / 4u)) {
    hash_rebuild(cache);
  }
}

static uint32_t select_victim(struct WafexExtCache *cache) {
  uint32_t scanned = 0u;
  uint32_t first_active = WAFEX_EXT_CACHE_CAP;
  uint32_t first_unbound = WAFEX_EXT_CACHE_CAP;
  uint32_t first_bound_cold = WAFEX_EXT_CACHE_CAP;
  const uint32_t hi =
      (cache->active_hi > 0u && cache->active_hi <= WAFEX_EXT_CACHE_CAP)
          ? cache->active_hi
          : WAFEX_EXT_CACHE_CAP;
  if (cache->active == 0u) {
    return WAFEX_EXT_CACHE_CAP;
  }
  uint32_t hand = cache->clock_hand;
  if (hand >= hi) {
    hand = 0u;
  }
  // Prefer evicting unbound (stale-AS / old-PIE) entries before touching any
  // entry bound to the current AS, preventing the active-entry eviction cliff
  // under cross-exec churn while keeping CLOCK order within each tier.
  for (; scanned < hi; ++scanned) {
    const uint32_t idx = hand;
    hand = (hand + 1u == hi) ? 0u : (hand + 1u);
    struct WafexExtCacheEntry *e = &cache->entries[idx];
    if (e->valid == 0u) {
      continue;
    }
    const int is_bound = entry_is_bound_current_as(cache, idx);
    if (first_active == WAFEX_EXT_CACHE_CAP) {
      first_active = idx;
    }
    if (!is_bound && first_unbound == WAFEX_EXT_CACHE_CAP) {
      first_unbound = idx;
    }
#if WAFEX_EXT_CACHE_EVICT_CLOCK
    if (e->ref_bit != 0u) {
      e->ref_bit = 0u;
      continue;
    }
#endif
    if (!is_bound) {
      cache->clock_hand = hand;
      return idx;
    }
    if (first_bound_cold == WAFEX_EXT_CACHE_CAP) {
      first_bound_cold = idx;
    }
  }

  const uint32_t victim =
      (first_unbound != WAFEX_EXT_CACHE_CAP)
          ? first_unbound
          : ((first_bound_cold != WAFEX_EXT_CACHE_CAP) ? first_bound_cold
                                                       : first_active);
  if (victim != WAFEX_EXT_CACHE_CAP) {
    cache->clock_hand = (victim + 1u == hi) ? 0u : (victim + 1u);
  }
  return victim;
}

static int evict_one_live_entry(struct WafexExtCache *cache) {
  const uint32_t idx = select_victim(cache);
  if (idx == WAFEX_EXT_CACHE_CAP) {
    return 0;
  }
  retire_entry(cache, idx, 0u, 0);
  // Leave the cursor on the newly free entry. The next insert can claim it
  // directly instead of scanning the whole array for the one vacant slot.
  cache->clock_hand = idx;
  cache->stats.evictions += 1u;
  maybe_rebuild_hash(cache);
  return 1;
}

int WafexExtCacheEvictOne(struct WafexExtCache *cache) {
  if (cache == 0 || !evict_one_live_entry(cache)) {
    return 0;
  }
  // The victim's tail epoch is bumped by retire_entry before its handle is
  // queued. Drain that release before the installer retries slot allocation.
  flush_pending_releases(cache);
  return 1;
}

static uint32_t allocate_entry_slot(struct WafexExtCache *cache) {
  uint32_t scanned = 0u;
  // First pass: prefer an empty slot using clock_hand so inserts stay O(1)
  // amortized while spreading entries across the array.
  if (cache->active < WAFEX_EXT_CACHE_CAP) {
    for (; scanned < WAFEX_EXT_CACHE_CAP; ++scanned) {
#if defined(WAFEX_EXT_CACHE_TEST_ALLOC_PROBES)
      ++WafexExtCacheTestAllocProbeCount;
#endif
      uint32_t idx = cache->clock_hand;
      cache->clock_hand = (cache->clock_hand + 1u) & (WAFEX_EXT_CACHE_CAP - 1u);
      if (cache->entries[idx].valid == 0u) {
        return idx;
      }
    }
  }
  // Cache full: use the same bounded policy as explicit slot-pool eviction.
  const uint32_t victim = select_victim(cache);
  if (victim != WAFEX_EXT_CACHE_CAP) {
    retire_entry(cache, victim, 0u, 0);
    // InstallBlock may reserve a victim before calling the external installer;
    // point at that hole so the later insertion finds it in one probe.
    cache->clock_hand = victim;
    cache->stats.evictions += 1u;
    maybe_rebuild_hash(cache);
  }
  return victim;
}

static void flush_all_entries(struct WafexExtCache *cache,
                              uint64_t new_code_gen) {
  uint32_t i = 0u;
#if WAFEX_EXT_CACHE_FRAME_PFN
  if (cache->frame_cert_count != 0u) {
    zero_bytes(cache->frame_certs, sizeof(cache->frame_certs));
    zero_bytes(cache->frame_handles, sizeof(cache->frame_handles));
    cache->frame_cert_count = 0u;
  }
#endif
  // Global, address-space, overflow, and teardown flushes invalidate L1 in O(1).
  invalidate_l1(cache);
  // Flushes include entries retired in bulk, so clear all link slots before
  // queuing or releasing any module handle.
#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
  if (cache->chain_enabled != 0u) {
    if (!advance_chain_epoch(cache)) {
      cache->chain_enabled = 0u;
    }
  }
  if (cache->chain_enabled != 0u || cache->active_links != 0u) {
    clear_all_direct_links(cache);
  }
#endif
  // Even an empty cache must publish the global TailCache invalidation.
  bump_epoch(cache);

  // Fast Path 1: empty cache — skip all table scans/memsets (O(1)).
  if (cache->active == 0u) {
#if WAFEX_EXT_CACHE_AS_EPOCH
    if (cache->tombstones != 0u) {
      if (cache->as_epoch < WAFEX_EXT_CACHE_UINT32_MAX) {
        cache->as_epoch += 1u;
      } else {
        zero_u32_array(cache->hash, WAFEX_EXT_CACHE_HASH_CAP);
        zero_u32_array(cache->hash_as_epoch, WAFEX_EXT_CACHE_HASH_CAP);
        cache->as_epoch = 1u;
      }
      cache->tombstones = 0u;
    }
    cache->non_ro_active = 0u;
    cache->non_ro_len = 0u;
    cache->non_ro_overflow = 0u;
#else
    if (cache->tombstones != 0u) {
      zero_u32_array(cache->hash, WAFEX_EXT_CACHE_HASH_CAP);
      cache->tombstones = 0u;
    }
#endif
    if (cache->pfn_tombstones >= (WAFEX_EXT_CACHE_PFN_HASH_CAP / 4u)) {
      zero_u32_array(cache->pfn_hash, WAFEX_EXT_CACHE_PFN_HASH_CAP);
      cache->pfn_tombstones = 0u;
    }
    cache->active_hi = 0u;
    cache->sparse_count = 0u;
    cache->sparse_valid = 1u;
    cache->last_code_gen = new_code_gen;
    cache->prepared.valid = 0u;
    flush_pending_releases(cache);
    return;
  }

  // Fast Path 2: sparse active set — retire only tracked slots and logically
  // wipe hash[]/hash_as_epoch[] via O(1) as_epoch bump (AS_EPOCH=1).
#if WAFEX_EXT_CACHE_AS_EPOCH
  if (cache->sparse_valid != 0u &&
      cache->sparse_count <= WAFEX_EXT_CACHE_SPARSE_FLUSH_MAX) {
    const uint32_t sc = cache->sparse_count;
    for (i = 0u; i < sc; ++i) {
      const uint32_t idx = cache->sparse_slots[i];
      struct WafexExtCacheEntry *e = &cache->entries[idx];
      if (e->valid != 0u) {
        uint64_t handle = e->handle;
        track_entry_presence(cache, e, 0);
#if WAFEX_EXT_CACHE_PFN_IDX
        pfn_idx_remove_entry(cache, e, idx);
#endif
#if WAFEX_EXT_CACHE_VA_IDX
        va_idx_remove_entry(cache, e, idx);
#endif
        pfn_hash_remove_entry(cache, e, idx);
        cache->entry_as_epoch[idx] = 0u;
#if WAFEX_EXT_CACHE_BATCH_GROUPS
        uint8_t role = e->batch_role;
        e->batch_role = WAFEX_EXT_CACHE_BATCH_ROLE_SINGLE;
        cache->batch_next[idx] = 0u;
#endif
        e->valid = 0u;
        e->ref_bit = 0u;
        e->handle = 0u;
        e->table_slot = 0u;
        e->fn = 0;
        entry_set_page1_delta(e, 0);
        cache->stats.invalidations += 1u;
        cache->stats.flush_all_evictions += 1u;
#if WAFEX_EXT_CACHE_BATCH_GROUPS
        if (role == WAFEX_EXT_CACHE_BATCH_ROLE_SINGLE ||
            role == WAFEX_EXT_CACHE_BATCH_ROLE_HEAD) {
          queue_release(cache, handle);
        }
#else
        queue_release(cache, handle);
#endif
      }
    }
    if (cache->as_epoch < WAFEX_EXT_CACHE_UINT32_MAX) {
      cache->as_epoch += 1u;
    } else {
      zero_u32_array(cache->hash, WAFEX_EXT_CACHE_HASH_CAP);
      zero_u32_array(cache->hash_as_epoch, WAFEX_EXT_CACHE_HASH_CAP);
      cache->as_epoch = 1u;
    }
    if (cache->pfn_tombstones >= (WAFEX_EXT_CACHE_PFN_HASH_CAP / 4u)) {
      zero_u32_array(cache->pfn_hash, WAFEX_EXT_CACHE_PFN_HASH_CAP);
      cache->pfn_tombstones = 0u;
    }
    cache->tombstones = 0u;
    cache->active = 0u;
    cache->stats.active = 0u;
    cache->non_ro_active = 0u;
    cache->non_ro_len = 0u;
    cache->non_ro_overflow = 0u;
#if WAFEX_EXT_CACHE_BATCH_GROUPS
    cache->batch_active = 0u;
#endif
    cache->active_hi = 0u;
    cache->sparse_count = 0u;
    cache->sparse_valid = 1u;
    cache->last_code_gen = new_code_gen;
    cache->prepared.valid = 0u;
    flush_pending_releases(cache);
    return;
  }
#endif

  // Fast Path 3: dense/churned cache — bound scan by active_hi high-water mark.
  const uint32_t hi =
      cache->active_hi <= WAFEX_EXT_CACHE_CAP ? cache->active_hi
                                              : WAFEX_EXT_CACHE_CAP;
  for (; i < hi; ++i) {
    struct WafexExtCacheEntry *e = &cache->entries[i];
    if (e->valid != 0u) {
      uint64_t handle = e->handle;
#if WAFEX_EXT_CACHE_BATCH_GROUPS
      uint8_t role = e->batch_role;
      e->batch_role = WAFEX_EXT_CACHE_BATCH_ROLE_SINGLE;
      cache->batch_next[i] = 0u;
#endif
      e->valid = 0u;
      e->ref_bit = 0u;
      e->handle = 0u;
      e->table_slot = 0u;
      e->fn = 0;
      entry_set_page1_delta(e, 0);
      cache->stats.invalidations += 1u;
      cache->stats.flush_all_evictions += 1u;
#if WAFEX_EXT_CACHE_BATCH_GROUPS
      if (role == WAFEX_EXT_CACHE_BATCH_ROLE_SINGLE ||
          role == WAFEX_EXT_CACHE_BATCH_ROLE_HEAD) {
        queue_release(cache, handle);
      }
#else
      queue_release(cache, handle);
#endif
    }
  }
  zero_u32_array(cache->hash, WAFEX_EXT_CACHE_HASH_CAP);
  zero_u32_array(cache->pfn_hash, WAFEX_EXT_CACHE_PFN_HASH_CAP);
  cache->tombstones = 0u;
  cache->pfn_tombstones = 0u;
  cache->active = 0u;
  cache->stats.active = 0u;
  zero_bytes(cache->pfn_presence, sizeof(cache->pfn_presence));
  zero_bytes(cache->va_presence, sizeof(cache->va_presence));
  zero_bytes(cache->va_presence2, sizeof(cache->va_presence2));
#if WAFEX_EXT_CACHE_PFN_IDX
  zero_u32_array(cache->pfn_idx_head, WAFEX_EXT_CACHE_PFN_IDX_BUCKETS);
#endif
#if WAFEX_EXT_CACHE_VA_IDX
  zero_u32_array(cache->va_idx_head, WAFEX_EXT_CACHE_VA_IDX_BUCKETS);
#endif
#if WAFEX_EXT_CACHE_AS_EPOCH
  zero_u32_array(cache->hash_as_epoch, WAFEX_EXT_CACHE_HASH_CAP);
  cache->as_epoch = 1u;
  cache->non_ro_active = 0u;
  cache->non_ro_len = 0u;
  cache->non_ro_overflow = 0u;
#endif
#if WAFEX_EXT_CACHE_BATCH_GROUPS
  cache->batch_active = 0u;
#endif
  cache->active_hi = 0u;
  cache->sparse_count = 0u;
  cache->sparse_valid = 1u;
  cache->last_code_gen = new_code_gen;
  cache->prepared.valid = 0u;
  flush_pending_releases(cache);
}

static void switch_address_space(struct WafexExtCache *cache, uint64_t as_id) {
  invalidate_l1(cache);
  // Publish the switch before unlinking any edge or releasing a module slot.
  bump_epoch(cache);
#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
  if (cache->chain_enabled != 0u) (void)advance_chain_epoch(cache);
  if (cache->active_links != 0u) {
    clear_all_direct_links(cache);
  }
#endif
#if WAFEX_EXT_CACHE_AS_EPOCH
  if (cache->non_ro_active == 0u &&
#if WAFEX_EXT_CACHE_BATCH_GROUPS
      cache->batch_active == 0u &&
#endif
      cache->as_epoch < WAFEX_EXT_CACHE_UINT32_MAX) {
    // O(1) logical unbind: every surviving entry is RO-reusable singleton and
    // its old hash[] / entry_as_epoch[] stamp becomes stale immediately.
    cache->as_epoch += 1u;
    cache->tombstones = 0u;
    cache->non_ro_len = 0u;
    cache->non_ro_overflow = 0u;
    cache->prepared.valid = 0u;
    cache->last_as_id = as_id;
    flush_pending_releases(cache);
    return;
  }
  if (cache->non_ro_overflow == 0u &&
#if WAFEX_EXT_CACHE_BATCH_GROUPS
      cache->batch_active == 0u &&
#endif
      cache->as_epoch < WAFEX_EXT_CACHE_UINT32_MAX) {
    // O(non_ro_len) logical unbind: retire only tracked non-RO slots, then
    // advance as_epoch in O(1) if all non-RO entries cleared. Fail closed to
    // the full O(active_hi) scan if any non-RO count remains.
    uint32_t j = 0u;
    for (; j < cache->non_ro_len; ++j) {
      const uint32_t idx = cache->non_ro_ring[j];
      if (idx < WAFEX_EXT_CACHE_CAP && cache->entries[idx].valid != 0u &&
          !entry_is_ro_reusable(&cache->entries[idx])) {
        retire_entry(cache, idx, 0u, 0);
        ++cache->stats.invalidations;
      }
    }
    cache->non_ro_len = 0u;
    cache->non_ro_overflow = 0u;
    if (cache->non_ro_active == 0u) {
      cache->as_epoch += 1u;
      cache->tombstones = 0u;
      cache->prepared.valid = 0u;
      cache->last_as_id = as_id;
      flush_pending_releases(cache);
      return;
    }
  }
  {
    const uint32_t hi =
        cache->active_hi <= WAFEX_EXT_CACHE_CAP ? cache->active_hi
                                                : WAFEX_EXT_CACHE_CAP;
    uint32_t i = 0u;
    for (; i < hi; ++i) {
      struct WafexExtCacheEntry *entry = &cache->entries[i];
#if WAFEX_EXT_CACHE_BATCH_GROUPS
      // Batch modules may issue intra-module DirectModuleTarget tail jumps
      // across siblings without re-validating sibling PFNs on entry. Retire
      // any live batch group atomically on AS switch / UnbindAllMappings so a
      // half-bound/half-stale group can never survive fork()/execve().
      if (entry->valid != 0u &&
          (!entry_is_ro_reusable(entry) || cache->batch_next[i] != 0u)) {
        retire_entry(cache, i, 0u, 0);
        ++cache->stats.invalidations;
      } else if (entry->valid != 0u) {
        entry->bound_to_asid = 0u;
        cache->entry_as_epoch[i] = 0u;
      }
#else
      if (entry->valid != 0u && !entry_is_ro_reusable(entry)) {
        retire_entry(cache, i, 0u, 0);
        ++cache->stats.invalidations;
      } else if (entry->valid != 0u) {
        entry->bound_to_asid = 0u;
        cache->entry_as_epoch[i] = 0u;
      }
#endif
    }
    zero_u32_array(cache->hash, WAFEX_EXT_CACHE_HASH_CAP);
    zero_u32_array(cache->hash_as_epoch, WAFEX_EXT_CACHE_HASH_CAP);
    cache->tombstones = 0u;
    cache->as_epoch = 1u;
    cache->non_ro_active = 0u;
    cache->non_ro_len = 0u;
    cache->non_ro_overflow = 0u;
#if WAFEX_EXT_CACHE_BATCH_GROUPS
    cache->batch_active = 0u;
#endif
    maybe_rebuild_pfn_hash(cache);
    cache->prepared.valid = 0u;
    cache->last_as_id = as_id;
    flush_pending_releases(cache);
    return;
  }
#else
  uint32_t i = 0u;
  for (; i < WAFEX_EXT_CACHE_CAP; ++i) {
    struct WafexExtCacheEntry *entry = &cache->entries[i];
    if (entry->valid != 0u && !entry_is_ro_reusable(entry)) {
      retire_entry(cache, i, 0u, 0);
      ++cache->stats.invalidations;
    } else if (entry->valid != 0u) {
      // Retain the physical/content candidate but remove its old virtual key.
      // A live fetch plus source verification is required before rebinding it.
      entry->bound_to_asid = 0u;
    }
  }
  // Every surviving entry is now unbound (bound_to_asid == 0), so clear the
  // entire VA hash table in one linear pass instead of per-entry probing.
  zero_u32_array(cache->hash, WAFEX_EXT_CACHE_HASH_CAP);
  cache->tombstones = 0u;
  maybe_rebuild_pfn_hash(cache);
  cache->prepared.valid = 0u;
  cache->last_as_id = as_id;
  flush_pending_releases(cache);
#endif
}

static int entry_overlaps_va_range(const struct WafexExtCacheEntry *entry,
                                   uint64_t va_start, uint64_t va_end) {
  uint32_t page = 0u;
  if (va_end <= va_start) {
    return 0;
  }
  for (; page < entry->page_count && page < WAFEX_EXT_CACHE_MAX_PAGES; ++page) {
    const uint64_t p_start = entry_page_base(entry, page);
    const uint64_t p_last = p_start | (WAFEX_EXT_CACHE_PAGE_SIZE - 1ull);
    if (va_start <= p_last && (va_end - 1ull) >= p_start) {
      return 1;
    }
  }
  return 0;
}

static inline int prepared_pages_match_entry(
    const struct WafexExtCacheEntry *entry,
    const struct WafexExtCachePrepared *prepared) {
  const uint32_t pc = prepared->page_count;
  if (pc > entry->page_count || pc > WAFEX_EXT_CACHE_MAX_PAGES) {
    return 0;
  }
  if (pc == 1u) {
    return prepared->pages[0].guest_page_base == entry_va_start(entry) &&
           prepared->pages[0].phys_pfn == entry->phys_pfn[0] &&
           prepared->pages[0].page_generation == entry->page_generation[0];
  }
  for (uint32_t i = 0u; i < pc; ++i) {
    const uint64_t expected_base = entry_page_base(entry, i);
    if (prepared->pages[i].guest_page_base != expected_base ||
        prepared->pages[i].phys_pfn != entry->phys_pfn[i] ||
        prepared->pages[i].page_generation != entry->page_generation[i]) {
      return 0;
    }
  }
  return 1;
}

static inline int prepared_page_bases_match_entry(
    const struct WafexExtCacheEntry *entry,
    const struct WafexExtCachePrepared *prepared) {
  if (prepared->page_count > 1u &&
      entry_page_base(entry, 1u) != prepared->pages[1].guest_page_base) {
    return 0;
  }
  return 1;
}

static int pfn_find_source_match(struct WafexExtCache *cache,
                                 uint64_t source_hash_lo,
                                 uint64_t source_hash_hi,
                                 uint32_t source_length, unsigned limit,
                                 uint32_t *out_entry_index) {
  const struct WafexExtCachePrepared *prepared = &cache->prepared;
  const uint64_t pfn0 = prepared->pages[0].phys_pfn;
  const uint64_t pfn1 = prepared->page_count > 1u
                            ? prepared->pages[1].phys_pfn
                            : 0u;
  const uint32_t mask = (uint32_t)(WAFEX_EXT_CACHE_PFN_HASH_CAP - 1u);
  uint32_t pos;
  uint32_t step = 0u;
  if (pfn0 == ~0ULL || prepared->page_count == 0u ||
      prepared->page_count > WAFEX_EXT_CACHE_MAX_PAGES ||
      (prepared->page_count > 1u && pfn1 == ~0ULL)) {
    return 0;
  }
  pos = (uint32_t)(pfn_key_hash(pfn0, pfn1, prepared->guest_pc,
                               prepared->mode) & mask);
  for (; step < WAFEX_EXT_CACHE_PFN_HASH_CAP; ++step) {
    const uint32_t cur = cache->pfn_hash[pos];
    if (cur == WAFEX_EXT_CACHE_EMPTY) return 0;
    if (cur != WAFEX_EXT_CACHE_TOMBSTONE) {
      const uint32_t idx = cur - 1u;
      const struct WafexExtCacheEntry *entry = &cache->entries[idx];
      int match = !entry_is_bound_current_as(cache, idx) &&
                  entry->page_count == prepared->page_count &&
                  entry->code_gen == prepared->code_gen &&
                  pfn_key_matches_entry(entry, pfn0, pfn1, prepared->guest_pc,
                                        prepared->mode) &&
                  prepared_page_bases_match_entry(entry, prepared);
#if WAFEX_EXT_CACHE_MAX_PAGES > 2u
      for (uint32_t page = 2u; match && page < prepared->page_count; ++page) {
        if (entry->phys_pfn[page] != prepared->pages[page].phys_pfn) {
          match = 0;
        }
      }
#endif
      if (match) {
        if (!entry_is_ro_reusable(entry)) {
          cache->stats.rebind_perm_or_mode_rejects += 1u;
        } else if ((prepared->block_count == 0u ||
                    prepared->block_count == entry->count) &&
                   entry->count <= limit) {
          if (entry->source_hash_valid != prepared->source_hash_valid ||
              entry->source_len != source_length ||
              entry->source_hash_lo != source_hash_lo ||
              entry->source_hash_hi != source_hash_hi) {
            cache->stats.rebind_hash_mismatches += 1u;
          } else {
            if (out_entry_index != 0) *out_entry_index = idx;
            return 1;
          }
        }
      }
    }
    pos = (pos + 1u) & mask;
  }
#if WAFEX_EXT_CACHE_DIAG_PC_SHIFT
  // Existing single-hash pfn_presence pre-filter keeps common misses O(1).
  if (cache->pfn_presence[presence_index(pfn0)] != 0u) {
    const uint32_t hi =
        (cache->active_hi > 0u && cache->active_hi <= WAFEX_EXT_CACHE_CAP)
            ? cache->active_hi
            : WAFEX_EXT_CACHE_CAP;
    const uint64_t pg_off = prepared->guest_pc & (WAFEX_EXT_CACHE_PAGE_SIZE - 1ull);
    for (uint32_t i = 0u; i < hi; ++i) {
      const struct WafexExtCacheEntry *e = &cache->entries[i];
      if (e->valid != 0u && !entry_is_bound_current_as(cache, i) &&
          e->page_count == prepared->page_count &&
          e->code_gen == prepared->code_gen &&
          e->mode == prepared->mode &&
          e->phys_pfn[0] == pfn0 &&
          (prepared->page_count <= 1u || e->phys_pfn[1] == pfn1) &&
          e->guest_pc != prepared->guest_pc &&
          (e->guest_pc & (WAFEX_EXT_CACHE_PAGE_SIZE - 1ull)) == pg_off) {
        cache->stats.pfn_hash_miss_pc_shifted_same_pfn += 1u;
        break;
      }
    }
  }
#endif
  return 0;
}

static inline uint32_t entry_effective_hash_len(
    const struct WafexExtCacheEntry *entry) {
  return (entry->hash_len != 0u && entry->hash_len <= entry->source_len)
             ? (uint32_t)entry->hash_len
             : (uint32_t)entry->source_len;
}

static int snapshot_matches_entry_hash(const struct WafexExtCacheEntry *entry,
                                       const unsigned char *snapshot,
                                       unsigned snapshot_length,
                                       uint32_t *cached_len,
                                       uint64_t *cached_lo,
                                       uint64_t *cached_hi) {
  if (entry->source_hash_valid != 1u || entry->source_len == 0u) {
    return 0;
  }
  const uint32_t hlen = entry_effective_hash_len(entry);
  if (hlen == 0u || snapshot_length < hlen) {
    // Caller's snapshot is shorter than the proven executed span: fail closed.
    return 0;
  }
  if (entry->hash_len == 0u && (uint32_t)entry->source_len != snapshot_length) {
    // Unproven full-window entry must match exact snapshot length: fail closed.
    return 0;
  }
  if (*cached_len != hlen) {
    source_fingerprint(snapshot, hlen, cached_lo, cached_hi);
    *cached_len = hlen;
  }
  return entry->source_hash_lo == *cached_lo &&
         entry->source_hash_hi == *cached_hi;
}

static void remember_snapshot_source(struct WafexExtCache *cache,
                                     const unsigned char *snapshot,
                                     unsigned snapshot_length,
                                     uint32_t cached_len, uint64_t cached_lo,
                                     uint64_t cached_hi) {
  struct WafexExtCachePrepared *prepared = &cache->prepared;
  if (cached_len != snapshot_length) {
    clear_prepared_source(prepared);
    return;
  }
  prepared->proven_hash_len = 0u;
  prepared->source_hash_lo = cached_lo;
  prepared->source_hash_hi = cached_hi;
  prepared->source_hash_valid = 1u;
  prepared->source_ptr = snapshot;
  prepared->source_invalidation_serial = cache->invalidation_serial;
  prepared->source_hash_from_lookup = 1u;
}

static int rebind_matched_entry(struct WafexExtCache *cache, uint32_t idx) {
  struct WafexExtCacheEntry *entry = &cache->entries[idx];
#if WAFEX_EXT_CACHE_BATCH_GROUPS
  if (cache->batch_next[idx] != 0u) {
    // Defense-in-depth: never rebind one member of a batch group without
    // re-validating every sibling's PFN/mapping.
    retire_entry(cache, idx, 0u, 0);
    maybe_rebuild_hash(cache);
    flush_pending_releases(cache);
    return 0;
  }
#endif
  if (entry_is_bound_current_as(cache, idx) &&
      entry->as_id == cache->prepared.as_id &&
      entry->guest_pc == cache->prepared.guest_pc) {
    return 0;
  }

#if WAFEX_EXT_CACHE_FRAME_PFN
  // A rebound module is never a fresh compiler output, even if a caller
  // supplied new compiler metadata for the attempted installation.
  cache->frame_state[idx].fresh = 0u;
  if (cache->frame_state[idx].ro &&
      (cache->prepared.page_count != 1u ||
       cache->prepared.effective_writable || cache->prepared.pages[0].writable ||
       cache->prepared.need_data_cache_flush)) {
    frame_cert_drop(cache, idx);
    cache->frame_state[idx].ro = 0u;
  }
#endif
  int was_unbound = 0;
#if WAFEX_EXT_CACHE_AS_EPOCH
  was_unbound = entry_is_ro_reusable(entry) &&
                !entry_is_bound_current_as(cache, idx);
#endif
  int pfns_unchanged = (entry->page_count == cache->prepared.page_count);
  for (uint32_t p = 0u; pfns_unchanged && p < entry->page_count; ++p) {
    if (entry->phys_pfn[p] != cache->prepared.pages[p].phys_pfn) {
      pfns_unchanged = 0;
    }
  }
  // The physical index key also contains guest_pc. A certified frame
  // rebind changes that key even when the physical page does not change.
#if WAFEX_EXT_CACHE_FRAME_PFN
  int pfn_key_unchanged =
      pfns_unchanged && entry->guest_pc == cache->prepared.guest_pc;
#endif
  int same_va_and_pfns =
      pfns_unchanged &&
      entry_va_start(entry) ==
          (cache->prepared.guest_pc & ~(WAFEX_EXT_CACHE_PAGE_SIZE - 1ull)) &&
      prepared_page_bases_match_entry(entry, &cache->prepared);
  if (!was_unbound) {
    hash_remove_entry(cache, entry, idx);
    invalidate_l1_entry(cache, entry, idx);
  }
  if (!same_va_and_pfns) {
    track_entry_presence(cache, entry, 0);
#if WAFEX_EXT_CACHE_VA_IDX
    va_idx_remove_entry(cache, entry, idx);
#endif
  }
#if WAFEX_EXT_CACHE_PFN_IDX
  if (!pfns_unchanged) {
    pfn_idx_remove_entry(cache, entry, idx);
  }
#endif
#if WAFEX_EXT_CACHE_FRAME_PFN
  if (!pfn_key_unchanged) pfn_hash_remove_entry(cache, entry, idx);
#endif
#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
  if (!was_unbound || cache->active_links != 0u) {
    uint32_t links_before = cache->active_links;
    invalidate_direct_links_for_entry(cache, entry->handle, entry->table_slot);
    if (!was_unbound || cache->active_links != links_before) {
      bump_epoch(cache);
    }
  }
#else
  if (!was_unbound) {
    bump_epoch(cache);
  }
#endif

  entry->as_id = cache->prepared.as_id;
  entry->guest_pc = cache->prepared.guest_pc;
  entry->code_gen = cache->prepared.code_gen;
  entry->bound_to_asid = 1u;
#if WAFEX_EXT_CACHE_AS_EPOCH
  cache->entry_as_epoch[idx] = cache->as_epoch;
#endif
  entry->page_count = cache->prepared.page_count;
  if (entry->page_count > 1u) {
    int32_t delta = 1;
    (void)page1_delta_from_bases(cache->prepared.pages[0].guest_page_base,
                                 cache->prepared.pages[1].guest_page_base,
                                 &delta);
    entry_set_page1_delta(entry, delta);
  } else {
    entry_set_page1_delta(entry, 0);
  }
  uint32_t page = 0u;
  for (; page < entry->page_count; ++page) {
    entry->phys_pfn[page] = cache->prepared.pages[page].phys_pfn;
    entry->page_generation[page] =
        cache->prepared.pages[page].page_generation;
  }
  entry->ref_bit = 1u;
  if (!same_va_and_pfns) {
    track_entry_presence(cache, entry, 1);
#if WAFEX_EXT_CACHE_VA_IDX
    va_idx_add_entry(cache, idx);
#endif
  }
#if WAFEX_EXT_CACHE_PFN_IDX
  if (!pfns_unchanged) {
    pfn_idx_add_entry(cache, idx);
  }
#endif
#if WAFEX_EXT_CACHE_FRAME_PFN
  if (!pfn_key_unchanged) pfn_hash_insert_existing(cache, idx);
#endif
  hash_insert_existing(cache, idx);
  l1_insert(cache, idx);
  cache->stats.pfn_rebind_hits += 1u;
  maybe_rebuild_hash(cache);
  return 1;
}

static int rebind_prepared_with_snapshot(struct WafexExtCache *cache,
                                         const unsigned char *snapshot,
                                         unsigned snapshot_length,
                                         unsigned limit,
                                         uint32_t *cached_len,
                                         uint64_t *cached_lo,
                                         uint64_t *cached_hi) {
  const struct WafexExtCachePrepared *prepared = &cache->prepared;
  if (cache->enabled == 0u || prepared->valid == 0u || snapshot_length == 0u) {
    return 0;
  }
  if (prepared->effective_writable != 0u ||
      prepared->need_data_cache_flush != 0u ||
      cache->need_data_cache_flush != 0u || cache->force_single_step != 0u) {
    cache->stats.rebind_perm_or_mode_rejects += 1u;
    return 0;
  }
  const uint64_t pfn0 = prepared->pages[0].phys_pfn;
  const uint64_t pfn1 = prepared->page_count > 1u
                            ? prepared->pages[1].phys_pfn
                            : 0u;
  if (pfn0 == ~0ULL || prepared->page_count == 0u ||
      prepared->page_count > WAFEX_EXT_CACHE_MAX_PAGES ||
      (prepared->page_count > 1u && pfn1 == ~0ULL)) {
    return 0;
  }
  const uint32_t mask = (uint32_t)(WAFEX_EXT_CACHE_PFN_HASH_CAP - 1u);
  uint32_t pos = (uint32_t)(pfn_key_hash(pfn0, pfn1, prepared->guest_pc,
                                         prepared->mode) & mask);
  for (uint32_t step = 0u; step < WAFEX_EXT_CACHE_PFN_HASH_CAP; ++step) {
    const uint32_t cur = cache->pfn_hash[pos];
    if (cur == WAFEX_EXT_CACHE_EMPTY) {
#if WAFEX_EXT_CACHE_DIAG_PC_SHIFT
  // Existing single-hash pfn_presence pre-filter keeps common misses O(1).
  if (cache->pfn_presence[presence_index(pfn0)] != 0u) {
    const uint32_t hi =
        (cache->active_hi > 0u && cache->active_hi <= WAFEX_EXT_CACHE_CAP)
            ? cache->active_hi
            : WAFEX_EXT_CACHE_CAP;
    const uint64_t pg_off = prepared->guest_pc & (WAFEX_EXT_CACHE_PAGE_SIZE - 1ull);
    for (uint32_t i = 0u; i < hi; ++i) {
      const struct WafexExtCacheEntry *e = &cache->entries[i];
      if (e->valid != 0u && !entry_is_bound_current_as(cache, i) &&
          e->page_count == prepared->page_count &&
          e->code_gen == prepared->code_gen &&
          e->mode == prepared->mode &&
          e->phys_pfn[0] == pfn0 &&
          (prepared->page_count <= 1u || e->phys_pfn[1] == pfn1) &&
          e->guest_pc != prepared->guest_pc &&
          (e->guest_pc & (WAFEX_EXT_CACHE_PAGE_SIZE - 1ull)) == pg_off) {
        cache->stats.pfn_hash_miss_pc_shifted_same_pfn += 1u;
        break;
      }
    }
  }
#endif
      return 0;
    }
    if (cur != WAFEX_EXT_CACHE_TOMBSTONE) {
      const uint32_t idx = cur - 1u;
      const struct WafexExtCacheEntry *entry = &cache->entries[idx];
      int match = !entry_is_bound_current_as(cache, idx) &&
                  entry->page_count == prepared->page_count &&
                  (entry->code_gen == prepared->code_gen ||
                   (cache->recheck_batch && entry->code_gen < prepared->code_gen &&
                    prepared->code_gen == cache->last_code_gen &&
                    prepared->as_id == cache->last_as_id &&
                    prepared->page_count == 1u && !prepared->pages[0].writable &&
                    prepared->pages[0].page_generation == prepared->code_gen &&
                    entry->source_len == snapshot_length &&
                    entry_effective_hash_len(entry) == snapshot_length)) &&
                  pfn_key_matches_entry(entry, pfn0, pfn1, prepared->guest_pc,
                                        prepared->mode) &&
                  prepared_page_bases_match_entry(entry, prepared);
#if WAFEX_EXT_CACHE_MAX_PAGES > 2u
      for (uint32_t page = 2u; match && page < prepared->page_count; ++page) {
        if (entry->phys_pfn[page] != prepared->pages[page].phys_pfn) {
          match = 0;
        }
      }
#endif
      if (match) {
        if (!entry_is_ro_reusable(entry)) {
          cache->stats.rebind_perm_or_mode_rejects += 1u;
        } else if ((prepared->block_count == 0u ||
                    prepared->block_count == entry->count) &&
                   entry->count <= limit) {
          if (!snapshot_matches_entry_hash(entry, snapshot, snapshot_length,
                                           cached_len, cached_lo,
                                           cached_hi)) {
            cache->stats.rebind_hash_mismatches += 1u;
          } else {
            const int detached = entry->code_gen != prepared->code_gen;
            const int restored = rebind_matched_entry(cache, idx);
            if (restored && detached) ++cache->rechecked_slots;
            return restored;
          }
        }
      }
    }
    pos = (pos + 1u) & mask;
  }
  return 0;
}

#if WAFEX_EXT_CACHE_FRAME_PFN
// This path is reached only with a fresh, permission-checked snapshot.
// The PFN/offset index selects candidates, never authorizes a hit.
static int rebind_frame_relative(struct WafexExtCache *cache,
                                 const unsigned char *snapshot,
                                 unsigned length, unsigned limit) {
  const struct WafexExtCachePrepared *p = &cache->prepared;
  if (!cache->enabled || !p->valid || snapshot == 0 || length == 0u ||
      length > WAFEX_EXT_CACHE_FRAME_SOURCE_MAX || p->page_count != 1u ||
      !p->guest_pc || p->guest_pc >= (1ULL << 47) ||
      p->effective_writable || p->pages[0].writable ||
      p->need_data_cache_flush || cache->need_data_cache_flush ||
      cache->force_single_step || p->pages[0].phys_pfn == ~0ull ||
      p->pages[0].guest_page_base !=
          (p->guest_pc & ~(WAFEX_EXT_CACHE_PAGE_SIZE - 1ull)) ||
      (p->guest_pc & (WAFEX_EXT_CACHE_PAGE_SIZE - 1ull)) + length >
          WAFEX_EXT_CACHE_PAGE_SIZE || cache->frame_cert_count == 0u) return 0;
  const uint32_t set = frame_cert_set(p->pages[0].phys_pfn, p->mode, p->guest_pc);
  for (uint32_t way = 0u; way < WAFEX_EXT_CACHE_FRAME_WAYS; ++way) {
    const struct WafexExtCacheFrameCert *cert = &cache->frame_certs[set][way];
    if (cert->handle == 0u || cert->source_length != length ||
        cert->entry_index >= WAFEX_EXT_CACHE_CAP) continue;
    const uint32_t idx = cert->entry_index;
    const struct WafexExtCacheEntry *e = &cache->entries[idx];
    if (!entry_is_ro_reusable(e) || !cache->frame_state[idx].ro ||
        entry_is_bound_current_as(cache, idx) || e->handle != cert->handle || e->table_slot != cert->table_slot ||
        e->fn == 0 || !is_valid_slot(e->table_slot) || e->page_count != 1u ||
        e->source_hash_valid != 1u || e->source_len != length ||
        e->mode != p->mode || e->phys_pfn[0] != p->pages[0].phys_pfn ||
        e->guest_pc == p->guest_pc ||
        (e->guest_pc & (WAFEX_EXT_CACHE_PAGE_SIZE - 1ull)) !=
            (p->guest_pc & (WAFEX_EXT_CACHE_PAGE_SIZE - 1ull)) ||
        e->count > limit || (p->block_count != 0u && p->block_count != e->count))
      continue;
#if WAFEX_EXT_CACHE_BATCH_GROUPS
    if (cache->batch_next[idx] != 0u ||
        e->batch_role != WAFEX_EXT_CACHE_BATCH_ROLE_SINGLE) continue;
#endif
    // The same RO object can move after a complete coarse write report.
    // Require the current address space, a fresh whole-window fetch and
    // byte-for-byte comparison. Neither a generation nor a PFN is proof.
    const int detached = e->code_gen != p->code_gen;
    if (detached) {
      if (!cache->recheck_batch || e->code_gen >= p->code_gen ||
          !cache->have_epoch || p->as_id != cache->last_as_id ||
          p->code_gen != cache->last_code_gen ||
          p->pages[0].page_generation != p->code_gen ||
          e->page_generation[0] != e->code_gen ||
          entry_effective_hash_len(e) != length) continue;
    } else if (e->page_generation[0] != p->pages[0].page_generation) {
      continue;
    }
    uint32_t i = 0u;
    for (; i < length && cert->source[i] == snapshot[i]; ++i) {}
    if (i != length) {
      ++cache->frame_byte_misses;
      continue;
    }
    const int restored = rebind_matched_entry(cache, idx);
    if (restored && detached) ++cache->rechecked_slots;
    return restored;
  }
  return 0;
}
#endif

static int rebind_prepared_fingerprint(struct WafexExtCache *cache,
                                       uint64_t hash_lo, uint64_t hash_hi,
                                       uint32_t source_length,
                                       unsigned limit) {
  uint32_t idx = 0u;
  if (cache->enabled == 0u || cache->prepared.valid == 0u ||
      source_length == 0u) {
    return 0;
  }
  if (cache->prepared.effective_writable != 0u ||
      cache->prepared.need_data_cache_flush != 0u ||
      cache->need_data_cache_flush != 0u || cache->force_single_step != 0u) {
    cache->stats.rebind_perm_or_mode_rejects += 1u;
    return 0;
  }
  if (!pfn_find_source_match(cache, hash_lo, hash_hi, source_length, limit,
                             &idx)) {
    return 0;
  }
  return rebind_matched_entry(cache, idx);
}

const struct WafexExtCacheEntry *WafexExtCacheFindPreparedEntry(
    struct WafexExtCache *cache, uint64_t as_id, uint64_t mode,
    uint64_t guest_pc, uint64_t handle, uint64_t table_slot) {
  uint32_t idx = 0u;
  struct WafexExtCacheEntry *entry;
  if (cache == 0 || handle == 0u || !is_valid_slot(table_slot) ||
      cache->prepared.valid == 0u || cache->prepared.as_id != as_id ||
      cache->prepared.mode != mode || cache->prepared.guest_pc != guest_pc) {
    return 0;
  }
  if (l1_find(cache, as_id, mode, guest_pc, &idx, 0)) {
    ++cache->stats.l1_hits;
  } else if (hash_find_pos(cache, as_id, mode, guest_pc, &idx, 0)) {
    ++cache->stats.l1_misses;
    l1_insert(cache, idx);
  } else {
    return 0;
  }
  entry = &cache->entries[idx];
  if (entry->valid == 0u || entry->as_id != as_id || entry->mode != mode ||
      entry->guest_pc != guest_pc || entry->handle != handle ||
      entry->table_slot != table_slot ||
      entry->code_gen != cache->prepared.code_gen ||
      !prepared_pages_match_entry(entry, &cache->prepared)) {
    return 0;
  }
  entry->ref_bit = 1u;
  return entry;
}

static void invalidate_range(struct WafexExtCache *cache, uint64_t as_id,
                             uint64_t va_start, uint64_t va_end) {
  uint32_t i = 0u;
  if (cache->active == 0u || !va_presence_maybe_range(cache, va_start, va_end)) {
    cache->stats.va_inval_fast_skips += 1u;
    return;
  }
#if WAFEX_EXT_CACHE_VA_IDX
  if (va_end > va_start) {
    const uint64_t first_page = va_start & ~(WAFEX_EXT_CACHE_PAGE_SIZE - 1ull);
    const uint64_t last_page = (va_end - 1ull) & ~(WAFEX_EXT_CACHE_PAGE_SIZE - 1ull);
    const uint64_t span_pages =
        ((last_page - first_page) / WAFEX_EXT_CACHE_PAGE_SIZE) + 1ull;
    if (span_pages <= WAFEX_EXT_CACHE_VA_IDX_MAX_PAGES) {
      uint32_t retired = 0u;
      uint64_t p = first_page;
      for (;;) {
        if (cache->va_presence[presence_index(p)] != 0u &&
            cache->va_presence2[presence_index2(p)] != 0u) {
          const uint32_t bucket = va_idx_bucket(p);
          uint32_t tok = cache->va_idx_head[bucket];
          while (tok != 0u) {
            const uint32_t node = tok - 1u;
            const uint32_t next = cache->va_idx_next[node];
            const uint32_t idx = node / WAFEX_EXT_CACHE_MAX_PAGES;
            const uint32_t page = node % WAFEX_EXT_CACHE_MAX_PAGES;
            struct WafexExtCacheEntry *e = &cache->entries[idx];
            if (e->valid != 0u && page < e->page_count &&
                (as_id == 0u || e->as_id == as_id) &&
                entry_page_base(e, page) == p) {
              int restart = 0;
              if (e->page_count > 1u &&
                  va_idx_bucket(entry_page_base(e, 0u)) ==
                      va_idx_bucket(entry_page_base(e, 1u))) {
                restart = 1;
              }
              retire_entry(cache, idx, 0u, 0);
              cache->stats.invalidations += 1u;
              cache->stats.range_inval_evictions += 1u;
              retired += 1u;
              if (restart) {
                tok = cache->va_idx_head[bucket];
                continue;
              }
            }
            tok = next;
          }
        }
        if (p == last_page) {
          break;
        }
        p += WAFEX_EXT_CACHE_PAGE_SIZE;
      }
      if (retired > 0u) {
        cache->stats.va_inval_scans += 1u;
        maybe_rebuild_hash(cache);
      } else {
        cache->stats.va_inval_fast_skips += 1u;
      }
      return;
    }
  }
#endif
  const uint32_t hi =
      cache->active_hi <= WAFEX_EXT_CACHE_CAP ? cache->active_hi
                                              : WAFEX_EXT_CACHE_CAP;
  cache->stats.va_inval_scans += 1u;
  for (; i < hi; ++i) {
    struct WafexExtCacheEntry *e = &cache->entries[i];
    if (e->valid == 0u) {
      continue;
    }
    if (as_id != 0u && e->as_id != as_id) {
      continue;
    }
    if (entry_overlaps_va_range(e, va_start, va_end)) {
      retire_entry(cache, i, 0u, 0);
      cache->stats.invalidations += 1u;
      cache->stats.range_inval_evictions += 1u;
    }
  }
  maybe_rebuild_hash(cache);
}

static void invalidate_writable_alias(struct WafexExtCache *cache,
                                      uint64_t as_id, uint64_t va_start,
                                      uint64_t va_end, uint64_t phys_pfn) {
  uint32_t i = 0u;
  int may_match_pfn = phys_pfn != ~0ULL &&
                      cache->pfn_presence[presence_index(phys_pfn)] != 0u;
  int may_match_va = va_presence_maybe_range(cache, va_start, va_end);
  if (!may_match_pfn && !may_match_va) {
    bump_epoch(cache);
    cache->stats.alias_inval_fast_skips += 1u;
    cache->need_data_cache_flush = 1u;
    cache->force_single_step = 1u;
    cache->stats.order_b_flushes += 1u;
    return;
  }
#if WAFEX_EXT_CACHE_PFN_IDX
  if (may_match_pfn && !may_match_va) {
    const uint32_t bucket = pfn_idx_bucket(phys_pfn);
    uint32_t tok = cache->pfn_idx_head[bucket];
    uint32_t retired = 0u;
    while (tok != 0u) {
      const uint32_t node = tok - 1u;
      const uint32_t next = cache->pfn_idx_next[node];
      const uint32_t idx = node / WAFEX_EXT_CACHE_MAX_PAGES;
      const uint32_t page = node % WAFEX_EXT_CACHE_MAX_PAGES;
      struct WafexExtCacheEntry *e = &cache->entries[idx];
      if (e->valid != 0u && page < e->page_count &&
          e->phys_pfn[page] == phys_pfn) {
        int restart = 0;
        if (e->page_count > 1u &&
            pfn_idx_bucket(e->phys_pfn[0]) == pfn_idx_bucket(e->phys_pfn[1])) {
          restart = 1;
        }
        retire_entry(cache, idx, 0u, 0);
        cache->stats.invalidations += 1u;
        retired += 1u;
        if (restart) {
          tok = cache->pfn_idx_head[bucket];
          continue;
        }
      }
      tok = next;
    }
    if (retired > 0u) {
      cache->stats.alias_inval_scans += 1u;
      maybe_rebuild_hash(cache);
    } else {
      cache->stats.alias_inval_fast_skips += 1u;
    }
    bump_epoch(cache);
    cache->need_data_cache_flush = 1u;
    cache->force_single_step = 1u;
    cache->stats.order_b_flushes += 1u;
    return;
  }
#endif
  const uint32_t hi =
      cache->active_hi <= WAFEX_EXT_CACHE_CAP ? cache->active_hi
                                              : WAFEX_EXT_CACHE_CAP;
  cache->stats.alias_inval_scans += 1u;
  for (; i < hi; ++i) {
    struct WafexExtCacheEntry *e = &cache->entries[i];
    if (e->valid == 0u) {
      continue;
    }
    int hit = 0;
    if (phys_pfn != ~0ULL) {
      uint32_t p = 0u;
      for (; p < e->page_count && p < WAFEX_EXT_CACHE_MAX_PAGES; ++p) {
        if (e->phys_pfn[p] == phys_pfn) {
          hit = 1;
          break;
        }
      }
    }
    if (!hit && (as_id == 0u || e->as_id == as_id) &&
        entry_overlaps_va_range(e, va_start, va_end)) {
      hit = 1;
    }
    if (hit) {
      retire_entry(cache, i, 0u, 0);
      cache->stats.invalidations += 1u;
    }
  }
  bump_epoch(cache);
  cache->need_data_cache_flush = 1u;
  cache->force_single_step = 1u;
  cache->stats.order_b_flushes += 1u;
  maybe_rebuild_hash(cache);
}

static uint32_t invalidate_phys_pfn(struct WafexExtCache *cache,
                                    uint64_t phys_pfn) {
  uint32_t retired = 0u;
  if (phys_pfn == ~0ULL ||
      cache->pfn_presence[presence_index(phys_pfn)] == 0u) {
    cache->stats.phys_inval_fast_skips += 1u;
    return 0u;
  }
#if WAFEX_EXT_CACHE_PFN_IDX
  const uint32_t bucket = pfn_idx_bucket(phys_pfn);
  uint32_t tok = cache->pfn_idx_head[bucket];
  while (tok != 0u) {
    const uint32_t node = tok - 1u;
    const uint32_t next = cache->pfn_idx_next[node];
    const uint32_t idx = node / WAFEX_EXT_CACHE_MAX_PAGES;
    const uint32_t page = node % WAFEX_EXT_CACHE_MAX_PAGES;
    struct WafexExtCacheEntry *e = &cache->entries[idx];
    if (e->valid != 0u && page < e->page_count &&
        e->phys_pfn[page] == phys_pfn) {
      int restart = 0;
      if (e->page_count > 1u &&
          pfn_idx_bucket(e->phys_pfn[0]) == pfn_idx_bucket(e->phys_pfn[1])) {
        restart = 1;
      }
      retire_entry(cache, idx, 0u, 0);
      cache->stats.invalidations += 1u;
      cache->stats.phys_inval_evictions += 1u;
      retired += 1u;
      if (restart) {
        tok = cache->pfn_idx_head[bucket];
        continue;
      }
    }
    tok = next;
  }
  if (retired > 0u) {
    cache->stats.phys_inval_scans += 1u;
    maybe_rebuild_hash(cache);
  } else {
    cache->stats.phys_inval_fast_skips += 1u;
  }
  return retired;
#else
  uint32_t i = 0u;
  cache->stats.phys_inval_scans += 1u;
  for (; i < WAFEX_EXT_CACHE_CAP; ++i) {
    struct WafexExtCacheEntry *e = &cache->entries[i];
    if (e->valid == 0u) {
      continue;
    }
    uint32_t p = 0u;
    for (; p < e->page_count && p < WAFEX_EXT_CACHE_MAX_PAGES; ++p) {
      if (e->phys_pfn[p] == phys_pfn) {
        retire_entry(cache, i, 0u, 0);
        cache->stats.invalidations += 1u;
        cache->stats.phys_inval_evictions += 1u;
        retired += 1u;
        break;
      }
    }
  }
  if (retired > 0u) {
    maybe_rebuild_hash(cache);
  }
  return retired;
#endif
}

static void apply_event(struct WafexExtCache *cache,
                        const struct WafexExtCacheInvEvent *ev) {
  switch (ev->kind) {
  case WafexExtCacheInvAsSwitch:
#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
    bump_chain_epoch_for_invalidation(cache);
#endif
    switch_address_space(cache, ev->as_id);
    break;
  case WafexExtCacheInvUnbindAllMappings:
    cache->stats.unbind_all_calls += 1u;
#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
    bump_chain_epoch_for_invalidation(cache);
#endif
    switch_address_space(cache, cache->last_as_id);
    break;
  case WafexExtCacheInvKernelWriteRebindable:
    // Rebindable wildcard kernel write (C3 W148): keep coarse_code_gen
    // untouched on the caller side so hard flush_all_entries() is reserved
    // for InvOverflow/InvFlushAll/hard InvKernelWrite(0). Clear L1, all direct
    // tail links, bump as_epoch/chain_epoch, invalidate prepared source-hash
    // reuse, retire all non-RO entries and all 2-page entries lacking page-1
    // SipHash coverage (C3 W147), and retain clean RO entries strictly unbound
    // for live 128-bit SipHash-2-4 re-verification.
    ++cache->invalidation_serial;
    if (cache->invalidation_serial == 0u) cache->invalidation_serial = 1u;
    cache->stats.unbind_all_calls += 1u;
#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
    bump_chain_epoch_for_invalidation(cache);
#endif
    switch_address_space(cache, cache->last_as_id);
    break;
  case WafexExtCacheInvFlushAll:
  case WafexExtCacheInvOverflow:
#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
    bump_chain_epoch_for_invalidation(cache);
#endif
    flush_all_entries(cache, cache->last_code_gen);
    break;
  case WafexExtCacheInvKernelWrite:
    if (ev->phys_pfn == ~0ULL ||
        (ev->phys_pfn == 0u && ev->va_start == 0u &&
         (ev->va_end == ~0ULL || ev->va_end == 0u))) {
      // Unknown / wildcard kernel write: fail closed with flush_all.
#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
      bump_chain_epoch_for_invalidation(cache);
#endif
      flush_all_entries(cache, cache->last_code_gen);
    } else if (ev->phys_pfn != 0u) {
      // Targeted non-zero physical PFN: skip chain_epoch bump when zero
      // cached blocks matched (matching C3-w60 FlushRange fast-skip).
#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
      const uint64_t ev_before = cache->stats.phys_inval_evictions;
#endif
      (void)invalidate_phys_pfn(cache, ev->phys_pfn);
#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
      if (cache->stats.phys_inval_evictions != ev_before) {
        bump_chain_epoch_for_invalidation(cache);
      }
#endif
    } else {
      // Finite-range phys_pfn == 0: keep conservative chain_epoch bump.
#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
      bump_chain_epoch_for_invalidation(cache);
#endif
      (void)invalidate_phys_pfn(cache, ev->phys_pfn);
    }
    break;
  case WafexExtCacheInvFlushRange: {
    // Non-exec data FlushRange events that evict 0 entries leave all compiled
    // blocks and direct links valid; bump chain_epoch only on real eviction.
#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
    const uint64_t ev_before = cache->stats.range_inval_evictions;
#endif
    invalidate_range(cache, ev->as_id, ev->va_start, ev->va_end);
#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
    if (cache->stats.range_inval_evictions != ev_before) {
      bump_chain_epoch_for_invalidation(cache);
    }
#endif
    break;
  }
  case WafexExtCacheInvWritableAlias:
#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
    bump_chain_epoch_for_invalidation(cache);
#endif
    invalidate_writable_alias(cache, ev->as_id, ev->va_start, ev->va_end,
                              ev->phys_pfn);
    break;
  default:
#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
    bump_chain_epoch_for_invalidation(cache);
#endif
    flush_all_entries(cache, cache->last_code_gen);
    break;
  }
}

void WafexExtCacheInit(struct WafexExtCache *cache,
                       const struct WafexExtCacheGlue *glue) {
  if (cache == 0) {
    return;
  }
  zero_bytes(cache, sizeof(*cache));
  cache->epoch = 1u;
  cache->l1_generation = 1u;
  cache->sparse_valid = 1u;
#if WAFEX_EXT_CACHE_AS_EPOCH
  cache->as_epoch = 1u;
  cache->non_ro_active = 0u;
  cache->non_ro_len = 0u;
  cache->non_ro_overflow = 0u;
#endif
  if (glue != 0) {
    cache->glue = *glue;
  }
}

void WafexExtCacheSetEnabled(struct WafexExtCache *cache, uint32_t enabled) {
  if (cache == 0) {
    return;
  }
  cache->enabled = enabled ? 1u : 0u;
  if (!cache->enabled) {
    flush_all_entries(cache, cache->last_code_gen);
  }
}

#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
int WafexExtCacheChainSetEnabled(struct WafexExtCache *cache,
                                 uint32_t enabled) {
  if (cache == 0) {
    return 0;
  }
  enabled = enabled != 0u ? 1u : 0u;
  if (cache->chain_enabled == enabled) {
    return 1;
  }
  if (enabled != 0u) {
    if (!advance_chain_epoch(cache)) {
      clear_all_direct_links(cache);
      return 0;
    }
    cache->chain_enabled = 1u;
    return 1;
  }
  if (cache->chain_enabled != 0u && !advance_chain_epoch(cache)) {
    cache->chain_enabled = 0u;
  }
  clear_all_direct_links(cache);
  cache->chain_enabled = 0u;
  return 1;
}

int WafexExtCacheChainRegister(
    struct WafexExtCache *cache, uint64_t from_handle,
    uint64_t from_table_slot, uint32_t exit_index, uint64_t target_handle,
    uint64_t target_table_slot, uint32_t *tail_cache_slot) {
  uint32_t from_entry_index = 0u;
  uint32_t target_entry_index = 0u;
  if (tail_cache_slot == 0) {
    return 0;
  }
  if (cache == 0 || cache->chain_enabled == 0u ||
      cache->need_data_cache_flush != 0u || cache->force_single_step != 0u ||
      cache->prepared.need_data_cache_flush != 0u ||
      !find_live_handle_slot_index(cache, from_handle, from_table_slot,
                                   &from_entry_index) ||
      !find_live_handle_slot_index(cache, target_handle, target_table_slot,
                                   &target_entry_index)) {
    if (cache != 0 && cache->chain_enabled != 0u) {
      reject_registered_link_slot(cache, tail_cache_slot);
    } else {
      *tail_cache_slot = 0u;
    }
    return 0;
  }
  return WafexExtCacheChainRegisterEntries(
      cache, from_entry_index, target_entry_index, exit_index, tail_cache_slot);
}

int WafexExtCacheChainFindEntry(const struct WafexExtCache *cache,
                                uint64_t handle, uint64_t table_slot,
                                uint32_t *out_entry_index) {
  uint32_t i = 0u;
  uint32_t seen = 0u;
  if (cache == 0 || out_entry_index == 0 || cache->chain_enabled == 0u ||
      cache->active_links == 0u || handle == 0u || !is_valid_slot(table_slot)) {
    return 0;
  }
  const uint32_t active = cache->active_links;
  for (; i < WAFEX_EXT_CACHE_CHAIN_CAP && seen < active; ++i) {
    const struct WafexExtCacheDirectLink *link = &cache->direct_links[i];
    uint32_t entry_index;
    if (link->valid == 0u) {
      continue;
    }
    ++seen;
    if (link->from_handle == handle &&
        link->from_table_slot == (uint32_t)table_slot) {
      entry_index = link->from_entry_index;
    } else if (link->target_handle == handle &&
               link->target_table_slot == (uint32_t)table_slot) {
      entry_index = link->target_entry_index;
    } else {
      continue;
    }
    if (entry_matches_handle_slot(cache, entry_index, handle, table_slot)) {
      *out_entry_index = entry_index;
      return 1;
    }
  }
  return 0;
}

int WafexExtCacheChainRegisterEntries(
    struct WafexExtCache *cache, uint32_t from_entry_index,
    uint32_t target_entry_index, uint32_t exit_index,
    uint32_t *tail_cache_slot) {
  uint32_t i = 0u;
  uint32_t free_index = WAFEX_EXT_CACHE_CHAIN_CAP;
  uint32_t existing_index = WAFEX_EXT_CACHE_CHAIN_CAP;
  if (tail_cache_slot == 0) {
    return 0;
  }
  if (cache == 0 || cache->chain_enabled == 0u ||
      cache->need_data_cache_flush != 0u || cache->force_single_step != 0u ||
      cache->prepared.need_data_cache_flush != 0u ||
      from_entry_index >= WAFEX_EXT_CACHE_CAP ||
      target_entry_index >= WAFEX_EXT_CACHE_CAP ||
      cache->entries[from_entry_index].valid == 0u ||
      cache->entries[target_entry_index].valid == 0u ||
      !is_valid_slot(cache->entries[from_entry_index].table_slot) ||
      !is_valid_slot(cache->entries[target_entry_index].table_slot)) {
    if (cache != 0 && cache->chain_enabled != 0u) {
      reject_registered_link_slot(cache, tail_cache_slot);
    } else {
      *tail_cache_slot = 0u;
    }
    return 0;
  }
  const struct WafexExtCacheEntry *from = &cache->entries[from_entry_index];
  const struct WafexExtCacheEntry *target = &cache->entries[target_entry_index];
  if (from->handle == 0u || target->handle == 0u ||
      !entry_is_bound_current_as(cache, from_entry_index) ||
      !entry_is_bound_current_as(cache, target_entry_index) ||
      from->writable != 0u ||
      target->writable != 0u || from->as_id != target->as_id ||
      from->mode != target->mode) {
    reject_registered_link_slot(cache, tail_cache_slot);
    return 0;
  }
  const uint64_t from_handle = from->handle;
  const uint64_t from_table_slot = from->table_slot;
  const uint64_t target_handle = target->handle;
  const uint64_t target_table_slot = target->table_slot;
  const uint32_t active = cache->active_links;
  if (active == 0u) {
    free_index = 0u;
  } else {
    uint32_t seen = 0u;
    for (; i < WAFEX_EXT_CACHE_CHAIN_CAP; ++i) {
      struct WafexExtCacheDirectLink *link = &cache->direct_links[i];
      if (link->valid == 0u) {
        if (free_index == WAFEX_EXT_CACHE_CHAIN_CAP) {
          free_index = i;
          if (seen >= active) {
            break;
          }
        }
        continue;
      }
      ++seen;
      if (link->tail_cache_slot == tail_cache_slot &&
          (link->from_handle != from_handle ||
           link->from_table_slot != (uint32_t)from_table_slot ||
           link->exit_index != exit_index)) {
        invalidate_direct_link(cache, i);
        return 0;
      }
      if (link->from_handle == from_handle &&
          link->from_table_slot == (uint32_t)from_table_slot &&
          link->exit_index == exit_index) {
        existing_index = i;
        break;
      }
      if (seen >= active && free_index != WAFEX_EXT_CACHE_CHAIN_CAP) {
        break;
      }
    }
  }
  if (existing_index != WAFEX_EXT_CACHE_CHAIN_CAP) {
    const struct WafexExtCacheDirectLink *existing =
        &cache->direct_links[existing_index];
    if (existing->target_handle == target_handle &&
        existing->target_table_slot == (uint32_t)target_table_slot &&
        existing->tail_cache_slot == tail_cache_slot) {
      *tail_cache_slot = (uint32_t)target_table_slot;
      return 1;
    }
  } else if (free_index == WAFEX_EXT_CACHE_CHAIN_CAP) {
    *tail_cache_slot = 0u;
    return 0;
  }
  if (!advance_chain_epoch(cache)) {
    clear_all_direct_links(cache);
    *tail_cache_slot = 0u;
    return 0;
  }
  if (existing_index != WAFEX_EXT_CACHE_CHAIN_CAP) {
    clear_direct_link(cache, existing_index);
    free_index = existing_index;
  }
  struct WafexExtCacheDirectLink *link = &cache->direct_links[free_index];
  link->from_handle = from_handle;
  link->target_handle = target_handle;
  link->from_table_slot = (uint32_t)from_table_slot;
  link->target_table_slot = (uint32_t)target_table_slot;
  link->from_entry_index = from_entry_index;
  link->target_entry_index = target_entry_index;
  link->exit_index = exit_index;
  link->tail_cache_slot = tail_cache_slot;
  link->valid = 1u;
  ++cache->active_links;
  cache->stats.active_links = cache->active_links;
  *tail_cache_slot = (uint32_t)target_table_slot;
  return 1;
}

int WafexExtCacheChainClearSlot(struct WafexExtCache *cache,
                                uint64_t from_handle,
                                uint64_t from_table_slot,
                                uint32_t exit_index,
                                uint32_t *tail_cache_slot) {
  uint32_t i = 0u;
  if (tail_cache_slot == 0) {
    return 0;
  }
  if (cache == 0 || cache->chain_enabled == 0u) {
    *tail_cache_slot = 0u;
    return 0;
  }
  for (; i < WAFEX_EXT_CACHE_CHAIN_CAP; ++i) {
    const struct WafexExtCacheDirectLink *link = &cache->direct_links[i];
    if (link->valid != 0u && link->tail_cache_slot == tail_cache_slot) {
      const int matches = link->from_handle == from_handle &&
                          link->from_table_slot == (uint32_t)from_table_slot &&
                          link->exit_index == exit_index;
      invalidate_direct_link(cache, i);
      *tail_cache_slot = 0u;
      return matches;
    }
  }
  *tail_cache_slot = 0u;
  return 0;
}

int WafexExtCacheChainResolve(
    struct WafexExtCache *cache, uint64_t from_handle,
    uint64_t from_table_slot, uint32_t exit_index, uint64_t *out_target_handle,
    uint32_t *out_target_table_slot, uint64_t *out_chain_epoch) {
  uint32_t i = 0u;
  if (out_target_handle != 0) {
    *out_target_handle = 0u;
  }
  if (out_target_table_slot != 0) {
    *out_target_table_slot = 0u;
  }
  if (out_chain_epoch != 0) {
    *out_chain_epoch = cache != 0 ? cache->chain_epoch : 0u;
  }
  if (cache == 0 || cache->chain_enabled == 0u || out_target_handle == 0 ||
      out_target_table_slot == 0 || !is_valid_slot(from_table_slot)) {
    return 0;
  }
  for (; i < WAFEX_EXT_CACHE_CHAIN_CAP; ++i) {
    struct WafexExtCacheDirectLink *link = &cache->direct_links[i];
    if (link->valid == 0u || link->from_handle != from_handle ||
        link->from_table_slot != (uint32_t)from_table_slot ||
        link->exit_index != exit_index) {
      continue;
    }
    if (link->tail_cache_slot == 0 ||
        *link->tail_cache_slot != link->target_table_slot ||
        !entry_matches_handle_slot(cache, link->from_entry_index,
                                   link->from_handle,
                                   link->from_table_slot) ||
        !entry_matches_handle_slot(cache, link->target_entry_index,
                                   link->target_handle,
                                   link->target_table_slot)) {
      invalidate_direct_link(cache, i);
      if (out_chain_epoch != 0) {
        *out_chain_epoch = cache->chain_epoch;
      }
      return 0;
    }
    *out_target_handle = link->target_handle;
    *out_target_table_slot = link->target_table_slot;
    if (out_chain_epoch != 0) {
      *out_chain_epoch = cache->chain_epoch;
    }
    return 1;
  }
  return 0;
}

uint32_t WafexExtCacheChainClearAll(struct WafexExtCache *cache) {
  if (cache == 0) {
    return 0u;
  }
  const uint32_t count = cache->active_links;
  if (cache->chain_enabled != 0u && !advance_chain_epoch(cache)) {
    cache->chain_enabled = 0u;
  }
  clear_all_direct_links(cache);
  return count;
}

uint64_t WafexExtCacheChainGetEpoch(const struct WafexExtCache *cache) {
  return cache != 0 ? cache->chain_epoch : 0u;
}

uint32_t WafexExtCacheChainGetActive(const struct WafexExtCache *cache) {
  return cache != 0 ? cache->active_links : 0u;
}
#else
int WafexExtCacheChainSetEnabled(struct WafexExtCache *cache,
                                 uint32_t enabled) {
  return cache != 0 && enabled == 0u;
}

int WafexExtCacheChainRegister(
    struct WafexExtCache *cache, uint64_t from_handle,
    uint64_t from_table_slot, uint32_t exit_index, uint64_t target_handle,
    uint64_t target_table_slot, uint32_t *tail_cache_slot) {
  (void)cache;
  (void)from_handle;
  (void)from_table_slot;
  (void)exit_index;
  (void)target_handle;
  (void)target_table_slot;
  if (tail_cache_slot != 0) *tail_cache_slot = 0u;
  return 0;
}

int WafexExtCacheChainFindEntry(const struct WafexExtCache *cache,
                                uint64_t handle, uint64_t table_slot,
                                uint32_t *out_entry_index) {
  (void)cache;
  (void)handle;
  (void)table_slot;
  (void)out_entry_index;
  return 0;
}

int WafexExtCacheChainRegisterEntries(
    struct WafexExtCache *cache, uint32_t from_entry_index,
    uint32_t target_entry_index, uint32_t exit_index,
    uint32_t *tail_cache_slot) {
  (void)cache;
  (void)from_entry_index;
  (void)target_entry_index;
  (void)exit_index;
  if (tail_cache_slot != 0) *tail_cache_slot = 0u;
  return 0;
}

int WafexExtCacheChainClearSlot(struct WafexExtCache *cache,
                                uint64_t from_handle,
                                uint64_t from_table_slot,
                                uint32_t exit_index,
                                uint32_t *tail_cache_slot) {
  (void)cache;
  (void)from_handle;
  (void)from_table_slot;
  (void)exit_index;
  if (tail_cache_slot != 0) *tail_cache_slot = 0u;
  return 0;
}

int WafexExtCacheChainResolve(
    struct WafexExtCache *cache, uint64_t from_handle,
    uint64_t from_table_slot, uint32_t exit_index, uint64_t *out_target_handle,
    uint32_t *out_target_table_slot, uint64_t *out_chain_epoch) {
  (void)cache;
  (void)from_handle;
  (void)from_table_slot;
  (void)exit_index;
  if (out_target_handle != 0) *out_target_handle = 0u;
  if (out_target_table_slot != 0) *out_target_table_slot = 0u;
  if (out_chain_epoch != 0) *out_chain_epoch = 0u;
  return 0;
}

uint32_t WafexExtCacheChainClearAll(struct WafexExtCache *cache) {
  (void)cache;
  return 0u;
}

uint64_t WafexExtCacheChainGetEpoch(const struct WafexExtCache *cache) {
  (void)cache;
  return 0u;
}

uint32_t WafexExtCacheChainGetActive(const struct WafexExtCache *cache) {
  (void)cache;
  return 0u;
}
#endif

const uint64_t *WafexExtCacheGetTailEpochPtr(
    const struct WafexExtCache *cache) {
  return cache != 0 ? &cache->epoch : 0;
}

void WafexExtCacheUnbindAllMappings(struct WafexExtCache *cache) {
  if (cache == 0) {
    return;
  }
  ++cache->invalidation_serial;
  if (cache->invalidation_serial == 0u) cache->invalidation_serial = 1u;
  cache->stats.unbind_all_calls += 1u;
#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
  bump_chain_epoch_for_invalidation(cache);
#endif
  switch_address_space(cache, cache->last_as_id);
}

#if WAFEX_EXT_CACHE_BATCH_GROUPS
int WafexExtCacheBindBatchGroup(struct WafexExtCache *cache,
                                const uint32_t *entry_indices,
                                uint32_t count) {
  if (cache == 0 || entry_indices == 0 || count < 2u ||
      count > WAFEX_EXT_CACHE_BATCH_MAX) return 0;
  const uint32_t first = entry_indices[0];
  if (first >= WAFEX_EXT_CACHE_CAP || cache->entries[first].valid == 0u ||
      cache->entries[first].handle == 0u) return 0;
  const uint64_t handle = cache->entries[first].handle;
  for (uint32_t i = 0u; i < count; ++i) {
    const uint32_t idx = entry_indices[i];
    if (idx >= WAFEX_EXT_CACHE_CAP || cache->entries[idx].valid == 0u ||
        cache->entries[idx].handle != handle ||
        cache->batch_next[idx] != 0u) return 0;
    for (uint32_t j = 0u; j < i; ++j) {
      if (entry_indices[j] == idx) return 0;
    }
  }
  for (uint32_t i = 0u; i < count; ++i) {
    const uint32_t idx = entry_indices[i];
#if WAFEX_EXT_CACHE_FRAME_PFN
    frame_cert_drop(cache, idx);
    cache->frame_state[idx].ro = 0u;
    cache->frame_state[idx].fresh = 0u;
#endif
    cache->entries[idx].batch_role =
        (uint8_t)(i == 0u ? WAFEX_EXT_CACHE_BATCH_ROLE_HEAD
                          : WAFEX_EXT_CACHE_BATCH_ROLE_FOLLOWER);
    cache->batch_next[idx] = entry_indices[(i + 1u) % count] + 1u;
  }
  cache->batch_active += count;
  return 1;
}

int WafexExtCacheInstallBatchGroup(
    struct WafexExtCache *cache, uint64_t as_id, uint64_t mode,
    uint64_t code_gen, uint64_t handle,
    const struct WafexExtCacheBatchMember *members, uint32_t count,
    uint32_t *out_entry_indices) {
  if (cache == 0) return 0;
  if (handle == 0u) return 0;
  if (members == 0 || count < 2u || count > WAFEX_EXT_CACHE_BATCH_MAX ||
      count > WAFEX_EXT_CACHE_CAP || !cache->enabled ||
      cache->force_single_step != 0u || cache->need_data_cache_flush != 0u) {
    queue_release(cache, handle);
    flush_pending_releases(cache);
    cache->stats.install_rollbacks += 1u;
    return 0;
  }
  for (uint32_t i = 0u; i < count; ++i) {
    const struct WafexExtCacheBatchMember *m = &members[i];
    if (m->fn == 0 || !is_valid_slot(m->table_slot) || m->count == 0u ||
        m->count > 0xffffu || m->writable != 0u ||
        m->page_count > WAFEX_EXT_CACHE_MAX_PAGES) {
      queue_release(cache, handle);
      flush_pending_releases(cache);
      cache->stats.install_rollbacks += 1u;
      return 0;
    }
    for (uint32_t j = 0u; j < i; ++j) {
      if (members[j].guest_pc == m->guest_pc) {
        queue_release(cache, handle);
        flush_pending_releases(cache);
        cache->stats.install_rollbacks += 1u;
        return 0;
      }
    }
  }

  // Retire any existing live duplicates (singletons or prior batch groups)
  // before checking capacity so we never needlessly evict unrelated entries.
  uint32_t dup_retired = 0u;
  for (uint32_t i = 0u; i < count; ++i) {
    uint32_t dup_idx = 0u;
    uint32_t dup_pos = 0u;
    if (hash_find_pos(cache, as_id, mode, members[i].guest_pc, &dup_idx,
                      &dup_pos)) {
      retire_entry(cache, dup_idx, dup_pos, 1);
      cache->stats.duplicate_retires += 1u;
      ++dup_retired;
    }
  }
  if (dup_retired != 0u) {
    maybe_rebuild_hash(cache);
    flush_pending_releases(cache);
  }

  // Pre-evict until active + count <= CAP BEFORE inserting any sibling so
  // allocate_entry_slot() can never evict a half-inserted sibling of this group.
  uint32_t evicted = 0u;
  while (cache->active + count > WAFEX_EXT_CACHE_CAP) {
    if (!evict_one_live_entry(cache)) {
      bump_epoch(cache);
      queue_release(cache, handle);
      flush_pending_releases(cache);
      cache->stats.install_rollbacks += 1u;
      return 0;
    }
    ++evicted;
  }
  if (evicted != 0u) {
    flush_pending_releases(cache);
  }

  const uint32_t saved_sparse_count = cache->sparse_count;
  const uint8_t saved_sparse_valid = cache->sparse_valid;
  uint32_t inserted_indices[WAFEX_EXT_CACHE_BATCH_MAX];
  uint32_t inserted = 0u;

  for (uint32_t i = 0u; i < count; ++i) {
    const struct WafexExtCacheBatchMember *m = &members[i];
    // Guarantee non-evicting empty slot allocation.
    if (cache->active >= WAFEX_EXT_CACHE_CAP) {
      goto fail_rollback;
    }
    uint32_t idx = allocate_entry_slot(cache);
    if (idx >= WAFEX_EXT_CACHE_CAP || cache->entries[idx].valid != 0u) {
      goto fail_rollback;
    }

    uint32_t page_count = m->page_count;
    int32_t page1_delta = 0;
    uint64_t phys_pfn[WAFEX_EXT_CACHE_MAX_PAGES];
    uint64_t page_gen[WAFEX_EXT_CACHE_MAX_PAGES];
    if (page_count > 0u) {
      const uint64_t pc_page = m->guest_pc & ~(WAFEX_EXT_CACHE_PAGE_SIZE - 1ull);
      if (m->pages[0].guest_page_base != pc_page) {
        goto fail_rollback;
      }
      if (page_count == 2u) {
        if (m->pages[0].guest_page_base == m->pages[1].guest_page_base) {
          if (m->pages[0].phys_pfn != m->pages[1].phys_pfn ||
              m->pages[0].page_generation != m->pages[1].page_generation) {
            goto fail_rollback;
          }
          page_count = 1u;
        } else if (!page1_delta_from_bases(m->pages[0].guest_page_base,
                                           m->pages[1].guest_page_base,
                                           &page1_delta)) {
          goto fail_rollback;
        }
      }
      for (uint32_t p = 0u; p < page_count; ++p) {
        phys_pfn[p] = m->pages[p].phys_pfn;
        page_gen[p] = m->pages[p].page_generation;
      }
    } else {
      uint64_t p0 = m->guest_pc & ~(WAFEX_EXT_CACHE_PAGE_SIZE - 1ull);
      uint64_t end_pc = (m->len > 0u) ? (m->guest_pc + (uint64_t)m->len - 1ull)
                                      : m->guest_pc;
      uint64_t p1 = end_pc & ~(WAFEX_EXT_CACHE_PAGE_SIZE - 1ull);
      page_count = (p1 > p0 && WAFEX_EXT_CACHE_MAX_PAGES >= 2u) ? 2u : 1u;
      if (page_count == 2u && !page1_delta_from_bases(p0, p1, &page1_delta)) {
        goto fail_rollback;
      }
      phys_pfn[0] = ~0ULL;
      page_gen[0] = code_gen;
      if (cache->glue.resolve_pfn != 0 &&
          !cache->glue.resolve_pfn(cache->glue.user_data, p0, &phys_pfn[0])) {
        goto fail_rollback;
      }
      if (page_count == 2u) {
        phys_pfn[1] = ~0ULL;
        page_gen[1] = code_gen;
        if (cache->glue.resolve_pfn != 0 &&
            !cache->glue.resolve_pfn(cache->glue.user_data, p1, &phys_pfn[1])) {
          goto fail_rollback;
        }
      }
    }

    struct WafexExtCacheEntry *e = &cache->entries[idx];
    e->as_id = as_id;
    e->mode = mode;
    e->guest_pc = m->guest_pc;
    e->code_gen = code_gen;
    e->handle = handle;
    e->table_slot = m->table_slot;
    e->fn = m->fn;
    e->count = m->count;
    e->writable = 0u;
#if WAFEX_EXT_CACHE_FRAME_PFN
    cache->frame_state[idx].ro = 0u;
    cache->frame_state[idx].fresh = 0u;
#endif
    e->source_len = m->source_len;
    e->source_hash_lo = m->source_hash_lo;
    e->source_hash_hi = m->source_hash_hi;
    e->source_hash_valid = (uint8_t)(m->source_hash_valid != 0u);
    e->bound_to_asid = 1u;
    e->page_count = page_count;
    entry_set_page1_delta(e, page1_delta);
    for (uint32_t p = 0u; p < page_count; ++p) {
      e->phys_pfn[p] = phys_pfn[p];
      e->page_generation[p] = page_gen[p];
    }
    e->batch_role = (uint8_t)(i == 0u ? WAFEX_EXT_CACHE_BATCH_ROLE_HEAD
                                      : WAFEX_EXT_CACHE_BATCH_ROLE_FOLLOWER);
    cache->batch_next[idx] = 0u;
    e->valid = 1u;
    if (idx >= cache->active_hi) {
      cache->active_hi = idx + 1u;
    }
    if (cache->sparse_valid != 0u) {
      if (cache->sparse_count < WAFEX_EXT_CACHE_SPARSE_FLUSH_MAX) {
        cache->sparse_slots[cache->sparse_count++] = idx;
      } else {
        cache->sparse_valid = 0u;
      }
    }
#if WAFEX_EXT_CACHE_AS_EPOCH
    cache->entry_as_epoch[idx] = cache->as_epoch;
    if (!entry_is_ro_reusable(e)) {
      non_ro_ring_record(cache, idx);
    }
#endif
    e->ref_bit = 0u;
    track_entry_presence(cache, e, 1);
#if WAFEX_EXT_CACHE_PFN_IDX
    pfn_idx_add_entry(cache, idx);
#endif
#if WAFEX_EXT_CACHE_VA_IDX
    va_idx_add_entry(cache, idx);
#endif
    hash_insert_existing(cache, idx);
    pfn_hash_insert_existing(cache, idx);
    cache->active += 1u;
    cache->stats.active = cache->active;
    cache->stats.installs += 1u;
    inserted_indices[inserted++] = idx;
  }

  if (!WafexExtCacheBindBatchGroup(cache, inserted_indices, count)) {
    goto fail_rollback;
  }
  if (out_entry_indices != 0) {
    for (uint32_t i = 0u; i < count; ++i) {
      out_entry_indices[i] = inserted_indices[i];
    }
  }
  return 1;

fail_rollback:
  bump_epoch(cache);
  for (uint32_t i = 0u; i < inserted; ++i) {
    retire_entry_unlink_only(cache, inserted_indices[i], 0u, 0);
  }
  cache->sparse_count = saved_sparse_count;
  cache->sparse_valid = saved_sparse_valid;
  maybe_rebuild_hash(cache);
  maybe_rebuild_pfn_hash(cache);
  queue_release(cache, handle);
  flush_pending_releases(cache);
  cache->stats.install_rollbacks += 1u;
  return 0;
}

uint32_t WafexExtCacheBatchGroupSize(const struct WafexExtCache *cache,
                                     uint32_t entry_index) {
  if (cache == 0 || entry_index >= WAFEX_EXT_CACHE_CAP ||
      cache->entries[entry_index].valid == 0u) return 0u;
  if (cache->batch_next[entry_index] == 0u) return 1u;
  uint32_t n = 0u, cur = entry_index;
  do {
    ++n;
    uint32_t nxt = cache->batch_next[cur];
    if (nxt == 0u || nxt > WAFEX_EXT_CACHE_CAP) break;
    cur = nxt - 1u;
  } while (cur != entry_index && n < WAFEX_EXT_CACHE_BATCH_MAX);
  return n;
}

uint32_t WafexExtCacheRetireGroup(struct WafexExtCache *cache,
                                  uint32_t entry_index) {
  if (cache == 0 || entry_index >= WAFEX_EXT_CACHE_CAP ||
      cache->entries[entry_index].valid == 0u) return 0u;
  const uint32_t retired = retire_entry_group_impl(cache, entry_index, 0u, 0);
  flush_pending_releases(cache);
  return retired;
}
#endif

int WafexExtCachePrepareBlock(
    struct WafexExtCache *cache, uint64_t as_id, uint64_t mode,
    uint64_t guest_pc, uint64_t global_code_gen,
    const struct WafexExtCachePage *pages, uint32_t page_count,
    uint32_t block_count, uint32_t effective_writable,
    uint32_t need_data_cache_flush) {
  uint32_t i = 0u;
  if (cache == 0 || page_count > WAFEX_EXT_CACHE_MAX_PAGES ||
      (page_count > 0u && pages == 0)) {
    return 0;
  }
  uint32_t eff_page_count = page_count;
  for (; i < page_count; ++i) {
    if ((pages[i].guest_page_base & (WAFEX_EXT_CACHE_PAGE_SIZE - 1ull)) != 0u) {
      return 0;
    }
  }
  if (page_count > 0u &&
      pages[0].guest_page_base != (guest_pc & ~(WAFEX_EXT_CACHE_PAGE_SIZE - 1ull))) {
    return 0;
  }
  if (page_count == 2u) {
    if (pages[0].guest_page_base == pages[1].guest_page_base) {
      if (pages[0].phys_pfn != pages[1].phys_pfn ||
          pages[0].page_generation != pages[1].page_generation) {
        return 0;
      }
      eff_page_count = 1u;
    } else if (!page1_delta_from_bases(pages[0].guest_page_base,
                                       pages[1].guest_page_base, 0)) {
      return 0;
    }
  }
  cache->prepared.as_id = as_id;
  cache->prepared.mode = mode;
  cache->prepared.guest_pc = guest_pc;
  cache->prepared.code_gen = global_code_gen;
  for (i = 0u; i < eff_page_count; ++i) {
    cache->prepared.pages[i] = pages[i];
  }
  if (page_count == 2u && eff_page_count == 1u) {
    cache->prepared.pages[0].writable =
        (pages[0].writable || pages[1].writable) ? 1u : 0u;
  }
  cache->prepared.page_count = eff_page_count;
  cache->prepared.block_count = block_count;
  cache->prepared.effective_writable = effective_writable ? 1u : 0u;
  cache->prepared.need_data_cache_flush = need_data_cache_flush ? 1u : 0u;
  cache->prepared.source_len = 0u;
  cache->prepared.source_hash_valid = 0u;
  cache->prepared.source_hash_lo = 0u;
  cache->prepared.source_hash_hi = 0u;
  cache->prepared.source_ptr = 0;
  cache->prepared.source_invalidation_serial = 0u;
  cache->prepared.source_hash_from_lookup = 0u;
  cache->prepared.proven_hash_len = 0u;
  cache->prepared.valid = 1u;
  if (need_data_cache_flush != 0u) {
    cache->need_data_cache_flush = 1u;
    cache->force_single_step = 1u;
  }
  return 1;
}

int WafexExtCacheRecordPreparedSourceExact(struct WafexExtCache *cache,
                                           uint64_t guest_pc,
                                           const unsigned char *source,
                                           unsigned source_length,
                                           unsigned consumed_bytes) {
  if (cache == 0 || source == 0 || source_length == 0u ||
      source_length > 0xffffu ||
      cache->prepared.valid == 0u ||
      cache->prepared.guest_pc != guest_pc) {
    return 0;
  }
  const unsigned proven = (!cache->recheck_batch &&
                           consumed_bytes > 0u && consumed_bytes <= source_length)
                              ? consumed_bytes
                              : 0u;
  const unsigned hlen = proven ? proven : source_length;
  source_fingerprint(source, hlen, &cache->prepared.source_hash_lo,
                     &cache->prepared.source_hash_hi);
  cache->prepared.source_len = source_length;
  cache->prepared.proven_hash_len = (uint16_t)proven;
  cache->prepared.source_hash_valid = 1u;
  cache->prepared.source_ptr = 0;
  cache->prepared.source_invalidation_serial = 0u;
  cache->prepared.source_hash_from_lookup = 0u;
  return 1;
}

int WafexExtCacheRecordPreparedSource(struct WafexExtCache *cache,
                                      uint64_t guest_pc,
                                      const unsigned char *source,
                                      unsigned source_length) {
  return WafexExtCacheRecordPreparedSourceExact(cache, guest_pc, source,
                                                source_length, 0u);
}

int WafexExtCacheRecordPreparedSource2Page(
    struct WafexExtCache *cache, uint64_t guest_pc,
    const unsigned char *page1_bytes, unsigned page1_length,
    unsigned consumed_bytes,
    const unsigned char *page2_bytes, unsigned page2_length) {
  if (cache == 0 || page1_bytes == 0 || page1_length == 0u ||
      page1_length > 0xffffu || page2_bytes == 0 ||
      page2_length != WAFEX_EXT_CACHE_PAGE_SIZE ||
      cache->prepared.valid == 0u ||
      cache->prepared.guest_pc != guest_pc ||
      cache->prepared.page_count != 2u ||
      cache->prepared.effective_writable != 0u) {
    return 0;
  }
  const unsigned proven = (consumed_bytes > 0u && consumed_bytes <= page1_length)
                              ? consumed_bytes
                              : 0u;
  const unsigned hlen = proven ? proven : page1_length;
  source_fingerprint_2page(page1_bytes, hlen, page2_bytes, page2_length,
                           &cache->prepared.source_hash_lo,
                           &cache->prepared.source_hash_hi);
  cache->prepared.source_len = page1_length;
  cache->prepared.proven_hash_len = (uint16_t)proven;
  cache->prepared.source_hash_valid = WAFEX_EXT_CACHE_SOURCE_HASH_2PAGE;
  cache->prepared.source_ptr = 0;
  cache->prepared.source_invalidation_serial = 0u;
  cache->prepared.source_hash_from_lookup = 0u;
  return 1;
}

int WafexExtCachePopulateHooks(
    struct WafexExtCache *cache,
    struct WafexPersistentDispatchHooks *out_hooks) {
  if (cache == 0 || out_hooks == 0) {
    return 0;
  }
  zero_bytes(out_hooks, sizeof(*out_hooks));
  out_hooks->version = WAFEX_PERSISTENT_DISPATCH_HOOKS_VERSION;
  out_hooks->struct_size = (uint32_t)sizeof(*out_hooks);
  out_hooks->opaque = cache;
#if defined(WAFEX_EXT_CACHE_HAS_DISPATCH_BRIDGE) && \
    defined(WAFEX_PERSISTENT_DISPATCH_HOOKS_VERSION) && \
    (WAFEX_PERSISTENT_DISPATCH_HOOKS_VERSION >= 3u)
  out_hooks->prepare_block = WafexExtCachePrepareBlockHook;
  out_hooks->compile_snapshot = WafexExtCacheCompileSnapshotHook;
  out_hooks->take_evictions = WafexExtCacheTakeEvictionsHook;
#endif
  out_hooks->lookup_block = WafexExtCacheLookupBlock;
  out_hooks->install_block = WafexExtCacheInstallBlock;
  out_hooks->release_block = WafexExtCacheReleaseBlock;
  out_hooks->release_all = WafexExtCacheReleaseAll;
  out_hooks->sync_invalidation = WafexExtCacheSyncInvalidation;
  out_hooks->on_data_cache_flush = WafexExtCacheOnDataCacheFlush;
  out_hooks->enable_direct_chaining = 0u;
  return 1;
}

int WafexExtCacheBindDispatchBridge(
    struct WafexExtCache *cache,
    struct WafexPersistentDispatchHooks *out_hooks) {
  return WafexExtCachePopulateHooks(cache, out_hooks);
}

#if defined(__GNUC__) || defined(__clang__)
#define WAFEX_EXT_CACHE_NOINLINE __attribute__((noinline))
#else
#define WAFEX_EXT_CACHE_NOINLINE
#endif

static void zero_lookup_outputs(uint64_t *out_handle, uint64_t *out_table_slot,
                                WafexSnapshotBlock *out_fn, unsigned *out_count,
                                unsigned *out_writable) {
  if (out_handle != 0) *out_handle = 0u;
  if (out_table_slot != 0) *out_table_slot = 0u;
  if (out_fn != 0) *out_fn = 0;
  if (out_count != 0) *out_count = 0u;
  if (out_writable != 0) *out_writable = 0u;
}

WAFEX_EXT_CACHE_NOINLINE static int lookup_finish_with_resolve(
    struct WafexExtCache *cache, uint32_t idx, uint32_t hash_pos,
    int has_hash_pos, int has_prepared, uint64_t *out_handle,
    uint64_t *out_table_slot, WafexSnapshotBlock *out_fn, unsigned *out_count,
    unsigned *out_writable) {
  struct WafexExtCacheEntry *e = &cache->entries[idx];
  uint64_t live_slot = e->table_slot;
  WafexSnapshotBlock live_fn = e->fn;
  if (!cache->glue.resolve_slot(cache->glue.user_data, e->handle,
                                e->table_slot, &live_slot, &live_fn) ||
      live_fn == 0 || !is_valid_slot(live_slot)) {
    retire_entry(cache, idx, hash_pos, has_hash_pos);
    flush_pending_releases(cache);
    cache->stats.stale_replaces += 1u;
    cache->stats.misses += 1u;
    maybe_rebuild_hash(cache);
    zero_lookup_outputs(out_handle, out_table_slot, out_fn, out_count,
                        out_writable);
    return WafexPersistentBlockMiss;
  }
  e->table_slot = live_slot;
  e->fn = live_fn;
#if WAFEX_EXT_CACHE_EVICT_CLOCK
  e->ref_bit = 1u;
#endif
  if (has_prepared && has_hash_pos) {
    l1_insert(cache, idx);
  }
  *out_handle = e->handle;
  *out_table_slot = live_slot;
  *out_fn = live_fn;
  *out_count = e->count;
  *out_writable = e->writable;
  cache->stats.hits += 1u;
  return WafexPersistentBlockReady;
}

WAFEX_EXT_CACHE_NOINLINE static int lookup_block_slow(
    struct WafexExtCache *cache, uint64_t guest_pc, unsigned limit,
    uint64_t *out_handle, uint64_t *out_table_slot, WafexSnapshotBlock *out_fn,
    unsigned *out_count, unsigned *out_writable) {
  zero_lookup_outputs(out_handle, out_table_slot, out_fn, out_count,
                      out_writable);
  if (cache == 0 || out_handle == 0 || out_table_slot == 0 || out_fn == 0 ||
      out_count == 0 || out_writable == 0) {
    return WafexPersistentBlockError;
  }
  if (!cache->enabled) {
    cache->stats.misses += 1u;
    return WafexPersistentBlockMiss;
  }

  int has_prepared = (cache->prepared.valid != 0u &&
                      cache->prepared.guest_pc == guest_pc);
  uint64_t key_as_id = has_prepared ? cache->prepared.as_id : cache->last_as_id;
  uint64_t key_mode = has_prepared ? cache->prepared.mode : 0u;
  uint64_t key_gen = has_prepared ? cache->prepared.code_gen : cache->last_code_gen;

  if (cache->force_single_step ||
      (has_prepared && (cache->prepared.effective_writable ||
                        cache->prepared.need_data_cache_flush))) {
    *out_writable = 1u;
    cache->stats.misses += 1u;
    return WafexPersistentBlockMiss;
  }

  uint32_t idx = 0u;
  uint32_t hash_pos = 0u;
  uint32_t l1_way = 0u;
  int has_hash_pos = 0;
  int found_in_l1 =
      has_prepared &&
      l1_find(cache, key_as_id, key_mode, guest_pc, &idx, &l1_way);
  if (has_prepared) {
    if (found_in_l1) {
      cache->stats.l1_hits += 1u;
#if WAFEX_EXT_CACHE_L1_WAYS == 2u
      cache->l1_mru[l1_index(key_as_id, key_mode, guest_pc)] =
          (uint8_t)l1_way;
#endif
    } else {
      cache->stats.l1_misses += 1u;
    }
  }
  if (!found_in_l1) {
    if (!hash_find_pos(cache, key_as_id, key_mode, guest_pc, &idx,
                       &hash_pos)) {
      cache->stats.misses += 1u;
      return WafexPersistentBlockMiss;
    }
    has_hash_pos = 1;
  }

  struct WafexExtCacheEntry *e = &cache->entries[idx];
  if (e->code_gen != key_gen ||
      (has_prepared && !prepared_pages_match_entry(e, &cache->prepared))) {
    retire_entry(cache, idx, hash_pos, has_hash_pos);
    flush_pending_releases(cache);
    cache->stats.stale_replaces += 1u;
    cache->stats.misses += 1u;
    maybe_rebuild_hash(cache);
    return WafexPersistentBlockMiss;
  }
  if (e->writable != 0u || e->count > limit) {
    *out_writable = e->writable;
    cache->stats.misses += 1u;
    return WafexPersistentBlockMiss;
  }

  if (cache->glue.resolve_slot != 0) {
    return lookup_finish_with_resolve(cache, idx, hash_pos, has_hash_pos,
                                      has_prepared, out_handle, out_table_slot,
                                      out_fn, out_count, out_writable);
  }
  if (e->fn == 0 || !is_valid_slot(e->table_slot)) {
    retire_entry(cache, idx, hash_pos, has_hash_pos);
    flush_pending_releases(cache);
    cache->stats.misses += 1u;
    maybe_rebuild_hash(cache);
    return WafexPersistentBlockMiss;
  }

#if WAFEX_EXT_CACHE_EVICT_CLOCK
  e->ref_bit = 1u;
#endif
  if (has_prepared && has_hash_pos) {
    l1_insert(cache, idx);
  }
  *out_handle = e->handle;
  *out_table_slot = e->table_slot;
  *out_fn = e->fn;
  *out_count = e->count;
  *out_writable = e->writable;
  cache->stats.hits += 1u;
  return WafexPersistentBlockReady;
}

int WafexExtCacheLookupBlock(
    void *opaque, uint64_t guest_pc, unsigned limit, uint64_t *out_handle,
    uint64_t *out_table_slot, WafexSnapshotBlock *out_fn,
    unsigned *out_count, unsigned *out_writable) {
  struct WafexExtCache *cache = (struct WafexExtCache *)opaque;
  // Compact L1-hit fast path: zero stack frame and zero eager clearing of all
  // 5 out-pointers before confirming a valid L1 hit. All misses, stale-entry
  // cleanup, and error paths delegate to the noinline slow path.
  if (cache != 0 && out_handle != 0 && out_table_slot != 0 && out_fn != 0 &&
      out_count != 0 && out_writable != 0 && cache->enabled != 0u &&
      cache->force_single_step == 0u && cache->prepared.valid != 0u &&
      cache->prepared.guest_pc == guest_pc &&
      cache->prepared.effective_writable == 0u &&
      cache->prepared.need_data_cache_flush == 0u) {
    uint64_t key_as_id = cache->prepared.as_id;
    uint64_t key_mode = cache->prepared.mode;
    uint64_t l1_packed = l1_find_packed(cache, key_as_id, key_mode, guest_pc);
    if (l1_packed != 0ull) {
      uint32_t idx = (uint32_t)(l1_packed - 1ull);
      uint32_t l1_way = (uint32_t)(l1_packed >> 32);
      struct WafexExtCacheEntry *e = &cache->entries[idx];
      if (e->code_gen == cache->prepared.code_gen &&
          prepared_pages_match_entry(e, &cache->prepared) &&
          e->writable == 0u && e->count <= limit) {
        if (cache->glue.resolve_slot != 0) {
          cache->stats.l1_hits += 1u;
#if WAFEX_EXT_CACHE_L1_WAYS == 2u
          cache->l1_mru[l1_index(key_as_id, key_mode, guest_pc)] =
              (uint8_t)l1_way;
#endif
          return lookup_finish_with_resolve(cache, idx, 0u, 0, 1, out_handle,
                                            out_table_slot, out_fn, out_count,
                                            out_writable);
        }
        if (e->fn != 0 && is_valid_slot(e->table_slot)) {
          cache->stats.l1_hits += 1u;
#if WAFEX_EXT_CACHE_L1_WAYS == 2u
          cache->l1_mru[l1_index(key_as_id, key_mode, guest_pc)] =
              (uint8_t)l1_way;
#endif
#if WAFEX_EXT_CACHE_EVICT_CLOCK
          e->ref_bit = 1u;
#endif
          *out_handle = e->handle;
          *out_table_slot = e->table_slot;
          *out_fn = e->fn;
          *out_count = e->count;
          *out_writable = 0u;
          cache->stats.hits += 1u;
          return WafexPersistentBlockReady;
        }
      }
    }
  }
  return lookup_block_slow(cache, guest_pc, limit, out_handle, out_table_slot,
                           out_fn, out_count, out_writable);
}

int WafexExtCacheLookupBlockWithSnapshot(
    void *opaque, uint64_t guest_pc, unsigned limit,
    const unsigned char *snapshot, unsigned snapshot_length,
    uint64_t *out_handle, uint64_t *out_table_slot, WafexSnapshotBlock *out_fn,
    unsigned *out_count, unsigned *out_writable) {
  struct WafexExtCache *cache = (struct WafexExtCache *)opaque;
  uint32_t idx = 0u;
  uint32_t hash_pos = 0u;
  int has_hash_pos = 0;
  if (out_handle != 0) *out_handle = 0u;
  if (out_table_slot != 0) *out_table_slot = 0u;
  if (out_fn != 0) *out_fn = 0;
  if (out_count != 0) *out_count = 0u;
  if (out_writable != 0) *out_writable = 0u;
  if (cache == 0 || snapshot == 0 || snapshot_length == 0u ||
      snapshot_length > 0xffffu ||
      cache->prepared.valid == 0u || cache->prepared.guest_pc != guest_pc) {
    return WafexPersistentBlockError;
  }
  // Probe-before-hash (C1 W92 + C1 W129): defer clearing prepared source-hash
  // fields off the hot verified-hit path while preserving identical exit state.
  cache->prepared.source_len = snapshot_length;

  uint32_t cached_len = 0u;
  uint64_t cached_lo = 0u;
  uint64_t cached_hi = 0u;
  uint64_t l1_packed =
      l1_find_packed(cache, cache->prepared.as_id, cache->prepared.mode, guest_pc);
  int va_found = 0;
  int resolve_lookup_missed = 0;
  if (l1_packed != 0ull) {
    idx = (uint32_t)(l1_packed - 1ull);
    va_found = 1;
  } else {
    va_found = hash_find_pos(cache, cache->prepared.as_id, cache->prepared.mode,
                             guest_pc, &idx, &hash_pos);
    has_hash_pos = va_found;
  }
  if (va_found) {
    const struct WafexExtCacheEntry *entry = &cache->entries[idx];
    int snap_ok = snapshot_matches_entry_hash(entry, snapshot, snapshot_length,
                                              &cached_len, &cached_lo, &cached_hi);
    if (!snap_ok) {
      retire_entry(cache, idx, hash_pos, has_hash_pos);
      flush_pending_releases(cache);
      cache->stats.stale_replaces += 1u;
      maybe_rebuild_hash(cache);
    } else if (cache->enabled != 0u && cache->force_single_step == 0u &&
               cache->prepared.effective_writable == 0u &&
               cache->prepared.need_data_cache_flush == 0u &&
               cache->glue.resolve_slot != 0 && entry->writable == 0u &&
               entry->count <= limit &&
               entry->code_gen == cache->prepared.code_gen &&
               prepared_pages_match_entry(entry, &cache->prepared) &&
               out_handle != 0 && out_table_slot != 0 && out_fn != 0 &&
               out_count != 0 && out_writable != 0) {
      if (l1_packed != 0ull) {
        cache->stats.l1_hits += 1u;
#if WAFEX_EXT_CACHE_L1_WAYS == 2u
        cache->l1_mru[l1_index(cache->prepared.as_id, cache->prepared.mode,
                               guest_pc)] = (uint8_t)(l1_packed >> 32);
#endif
      } else {
        cache->stats.l1_misses += 1u;
      }
      const int result = lookup_finish_with_resolve(
          cache, idx, hash_pos, has_hash_pos, 1, out_handle, out_table_slot,
          out_fn, out_count, out_writable);
      if (result != WafexPersistentBlockMiss) {
        remember_snapshot_source(cache, snapshot, snapshot_length, cached_len,
                                 cached_lo, cached_hi);
        return result;
      }
      clear_prepared_source(&cache->prepared);
      resolve_lookup_missed = 1;
    } else if (cache->enabled != 0u && cache->force_single_step == 0u &&
               cache->prepared.effective_writable == 0u &&
               cache->prepared.need_data_cache_flush == 0u &&
               cache->glue.resolve_slot == 0 &&
               entry->writable == 0u && entry->count <= limit &&
               entry->code_gen == cache->prepared.code_gen &&
               entry->fn != 0 && is_valid_slot(entry->table_slot) &&
               prepared_pages_match_entry(entry, &cache->prepared) &&
               out_handle != 0 && out_table_slot != 0 && out_fn != 0 &&
               out_count != 0 && out_writable != 0) {
      struct WafexExtCacheEntry *mut = &cache->entries[idx];
      if (l1_packed != 0ull) {
        cache->stats.l1_hits += 1u;
#if WAFEX_EXT_CACHE_L1_WAYS == 2u
        cache->l1_mru[l1_index(cache->prepared.as_id, cache->prepared.mode,
                               guest_pc)] = (uint8_t)(l1_packed >> 32);
#endif
      } else {
        cache->stats.l1_misses += 1u;
        l1_insert(cache, idx);
      }
#if WAFEX_EXT_CACHE_EVICT_CLOCK
      mut->ref_bit = 1u;
#endif
      *out_handle = mut->handle;
      *out_table_slot = mut->table_slot;
      *out_fn = mut->fn;
      *out_count = mut->count;
      *out_writable = 0u;
      cache->stats.hits += 1u;
      remember_snapshot_source(cache, snapshot, snapshot_length, cached_len,
                               cached_lo, cached_hi);
      return WafexPersistentBlockReady;
    }
    if (!resolve_lookup_missed) {
      int result = WafexExtCacheLookupBlock(
          opaque, guest_pc, limit, out_handle, out_table_slot, out_fn,
          out_count, out_writable);
      if (result != WafexPersistentBlockMiss) {
        remember_snapshot_source(cache, snapshot, snapshot_length, cached_len,
                                 cached_lo, cached_hi);
        return result;
      }
      clear_prepared_source(&cache->prepared);
    }
  } else if (out_handle == 0 || out_table_slot == 0 || out_fn == 0 ||
             out_count == 0 || out_writable == 0) {
    clear_prepared_source(&cache->prepared);
    return WafexPersistentBlockError;
  } else if (!cache->enabled) {
    clear_prepared_source(&cache->prepared);
    cache->stats.misses += 1u;
    return WafexPersistentBlockMiss;
  } else if (cache->force_single_step || cache->prepared.effective_writable ||
             cache->prepared.need_data_cache_flush) {
    clear_prepared_source(&cache->prepared);
    *out_writable = 1u;
    cache->stats.misses += 1u;
    return WafexPersistentBlockMiss;
  } else {
    clear_prepared_source(&cache->prepared);
    cache->stats.l1_misses += 1u;
  }
  int rebound = rebind_prepared_with_snapshot(
      cache, snapshot, snapshot_length, limit, &cached_len, &cached_lo,
      &cached_hi);
#if WAFEX_EXT_CACHE_FRAME_PFN
  int frame_rebound = 0;
  if (!rebound) {
    frame_rebound = rebind_frame_relative(cache, snapshot, snapshot_length, limit);
    rebound = frame_rebound;
  }
#endif
  if (!rebound) {
    // Pure cold miss (or rejected rebind): leave source_hash_valid == 0 so
    // CompileSnapshot hashes [0, consumed_bytes) once post-compile.
    if (!va_found) {
      cache->stats.misses += 1u;
    }
    return WafexPersistentBlockMiss;
  }
  const int result = WafexExtCacheLookupBlock(
      opaque, guest_pc, limit, out_handle, out_table_slot, out_fn, out_count,
      out_writable);
#if WAFEX_EXT_CACHE_FRAME_PFN
  if (frame_rebound && result == WafexPersistentBlockReady)
    ++cache->frame_rebind_hits;
#endif
  return result;
}

int WafexExtCacheInstallBlock(
    void *opaque, uint64_t guest_pc, const unsigned char *bytes, unsigned len,
    unsigned limit, unsigned writable, uint64_t *out_handle,
    uint64_t *out_table_slot, WafexSnapshotBlock *out_fn,
    unsigned *out_count, unsigned *out_persistent) {
  struct WafexExtCache *cache = (struct WafexExtCache *)opaque;
  uint32_t source_len = 0u;
  uint32_t source_hash_valid = 0u;
  uint64_t source_hash_lo = 0u;
  uint64_t source_hash_hi = 0u;
  if (out_handle != 0) {
    *out_handle = 0u;
  }
  if (out_table_slot != 0) {
    *out_table_slot = 0u;
  }
  if (out_fn != 0) {
    *out_fn = 0;
  }
  if (out_count != 0) {
    *out_count = 0u;
  }
  if (out_persistent != 0) {
    *out_persistent = 0u;
  }
  if (cache == 0 || bytes == 0 || len == 0u || out_handle == 0 ||
      out_table_slot == 0 || out_fn == 0 || out_count == 0 ||
      out_persistent == 0 || cache->glue.install_module == 0) {
    return WafexPersistentBlockError;
  }

  int has_prepared = (cache->prepared.valid != 0u &&
                      cache->prepared.guest_pc == guest_pc);
  uint64_t key_as_id = has_prepared ? cache->prepared.as_id : cache->last_as_id;
  uint64_t key_mode = has_prepared ? cache->prepared.mode : 0u;
  uint64_t key_gen = has_prepared ? cache->prepared.code_gen : cache->last_code_gen;
  if (has_prepared && cache->prepared.source_hash_valid != 0u) {
    source_len = cache->prepared.source_len;
    source_hash_valid = cache->prepared.source_hash_valid;
    source_hash_lo = cache->prepared.source_hash_lo;
    source_hash_hi = cache->prepared.source_hash_hi;
  }

  int can_persist = cache->enabled && writable == 0u &&
                    (!has_prepared ||
                     (cache->prepared.effective_writable == 0u &&
                      cache->prepared.need_data_cache_flush == 0u)) &&
                    cache->need_data_cache_flush == 0u &&
                    cache->force_single_step == 0u;

  // Risk #1: when compile_snapshot is wired AND caller passed raw x86 bytes
  // (not already a compiled Wasm module), compile into cache->wasm_buf BEFORE
  // touching the host slot pool or cache table.
  int is_wasm_module = (len >= 4u && bytes[0] == 0x00u && bytes[1] == 0x61u &&
                        bytes[2] == 0x73u && bytes[3] == 0x6du);
  const uint8_t *install_bytes = bytes;
  uint32_t install_len = len;
  uint32_t block_count = 1u;
  if (has_prepared && cache->prepared.block_count > 0u) {
    block_count = cache->prepared.block_count;
  }
  if (cache->glue.compile_snapshot != 0 && !is_wasm_module) {
    uint32_t eff_limit = (writable != 0u || cache->force_single_step != 0u ||
                          (has_prepared && cache->prepared.effective_writable != 0u))
                             ? 1u
                             : limit;
    uint32_t decoded = 0u;
    int compiled = cache->glue.compile_snapshot(
        cache->glue.user_data, guest_pc, bytes, len, eff_limit, &decoded,
        cache->wasm_buf, WAFEX_EXT_CACHE_WASM_BUF);
    if (compiled == -1) {
      cache->stats.need_pages += 1u;
      return WafexPersistentBlockNeedPage;
    }
    if (compiled <= 0 || (uint32_t)compiled > WAFEX_EXT_CACHE_WASM_BUF ||
        decoded == 0u || (eff_limit > 0u && decoded > eff_limit)) {
      cache->stats.compile_errors += 1u;
      return WafexPersistentBlockError;
    }
    cache->stats.compiles += 1u;
    install_bytes = cache->wasm_buf;
    install_len = (uint32_t)compiled;
    block_count = decoded;
    if (len <= 0xffffu) {
      source_fingerprint(bytes, len, &source_hash_lo, &source_hash_hi);
      source_len = len;
      source_hash_valid = 1u;
    }
    if (has_prepared) {
      cache->prepared.source_len = source_len;
      cache->prepared.source_hash_lo = source_hash_lo;
      cache->prepared.source_hash_hi = source_hash_hi;
      cache->prepared.source_hash_valid = 1u;
      cache->prepared.block_count = block_count;
    }
  } else if (limit > 0u && block_count > limit) {
    return WafexPersistentBlockError;
  }
  if (block_count > 0xffffu) {
    cache->stats.compile_errors += 1u;
    return WafexPersistentBlockError;
  }

  // A caller that has already compiled a snapshot may still avoid allocating
  // another Z1 module: the retained immutable PFN candidate is verified by
  // the prepared guest-byte fingerprint before the existing slot is rebound.
  if (can_persist && source_hash_valid != 0u && source_len != 0u &&
      rebind_prepared_fingerprint(cache, source_hash_lo, source_hash_hi,
                                  source_len, limit)) {
    const int reused = WafexExtCacheLookupBlock(
        cache, guest_pc, limit, out_handle, out_table_slot, out_fn, out_count,
        out_persistent);
    if (reused == WafexPersistentBlockReady) {
      *out_persistent = 1u;
      if (has_prepared) cache->prepared.valid = 0u;
      return reused;
    }
  }

  // Make room in the host slot pool BEFORE calling install_module so an
  // exact-sized pool (capacity == WAFEX_EXT_CACHE_CAP) never returns FULL.
  if (can_persist) {
    uint32_t dup_idx = 0u;
    uint32_t dup_pos = 0u;
    if (hash_find_pos(cache, key_as_id, key_mode, guest_pc, &dup_idx, &dup_pos)) {
      const struct WafexExtCacheEntry *dup = &cache->entries[dup_idx];
      if (dup->valid != 0u && dup->writable == 0u &&
          dup->code_gen == key_gen && dup->count > block_count &&
          (!has_prepared ||
           (dup->page_count == cache->prepared.page_count &&
            prepared_pages_match_entry(dup, &cache->prepared)))) {
        // Never let a budget-truncated compile replace a strictly longer,
        // still-valid read-only block at the same (as_id, mode, guest_pc).
        // Execute the shorter block once as transient so the longer hot block
        // remains cached for full-budget lookups.
        can_persist = 0;
      } else {
        retire_entry(cache, dup_idx, dup_pos, 1);
        cache->stats.duplicate_retires += 1u;
        maybe_rebuild_hash(cache);
        flush_pending_releases(cache);
      }
    }
  }
  if (can_persist && cache->active >= WAFEX_EXT_CACHE_CAP) {
    uint32_t victim = allocate_entry_slot(cache);
    (void)victim;
    flush_pending_releases(cache);
  }

  uint64_t handle = 0u;
  uint64_t table_slot = 0u;
  WafexSnapshotBlock fn = 0;
  int installed = cache->glue.install_module(cache->glue.user_data, install_bytes,
                                             install_len, &handle, &table_slot,
                                             &fn);
  // If host pool returned failure (e.g., transient slots filled remaining
  // headroom), evict one live persistent entry and retry once.
  if ((!installed || handle == 0u || fn == 0 || !is_valid_slot(table_slot)) &&
      cache->active > 0u) {
    if (handle != 0u) {
      queue_release(cache, handle);
      handle = 0u;
    }
    (void)evict_one_live_entry(cache);
    flush_pending_releases(cache);
    cache->stats.install_retries += 1u;
    table_slot = 0u;
    fn = 0;
    installed = cache->glue.install_module(cache->glue.user_data, install_bytes,
                                           install_len, &handle, &table_slot,
                                           &fn);
  }
  if (!installed || handle == 0u || fn == 0 || !is_valid_slot(table_slot)) {
    if (handle != 0u) {
      queue_release(cache, handle);
      flush_pending_releases(cache);
      cache->stats.install_rollbacks += 1u;
    }
    return WafexPersistentBlockError;
  }

  if (limit > 0u && block_count > limit) {
    queue_release(cache, handle);
    flush_pending_releases(cache);
    cache->stats.install_rollbacks += 1u;
    return WafexPersistentBlockError;
  }

  *out_handle = handle;
  *out_table_slot = table_slot;
  *out_fn = fn;
  *out_count = block_count;

  if (!can_persist) {
    *out_persistent = 0u;
    if (has_prepared) {
      cache->prepared.valid = 0u;
    }
    if (writable != 0u || cache->force_single_step != 0u ||
        (has_prepared && cache->prepared.effective_writable != 0u)) {
      cache->stats.single_step_bypasses += 1u;
    }
    return WafexPersistentBlockReady;
  }

  uint32_t idx = allocate_entry_slot(cache);
  struct WafexExtCacheEntry *e = &cache->entries[idx];
  e->as_id = key_as_id;
  e->mode = key_mode;
  e->guest_pc = guest_pc;
  e->code_gen = key_gen;
  e->handle = handle;
  e->table_slot = table_slot;
  e->fn = fn;
  e->count = block_count;
  e->writable = 0u;
#if WAFEX_EXT_CACHE_FRAME_PFN
  cache->frame_state[idx].ro = (uint8_t)(has_prepared && cache->prepared.page_count == 1u &&
      !cache->prepared.effective_writable && !cache->prepared.pages[0].writable &&
      !cache->prepared.need_data_cache_flush);
  cache->frame_state[idx].fresh = cache->frame_state[idx].ro;
#endif
  e->source_len = source_len;
  e->hash_len = (has_prepared && cache->prepared.proven_hash_len <= source_len)
                    ? cache->prepared.proven_hash_len
                    : 0u;
  e->source_hash_lo = source_hash_lo;
  e->source_hash_hi = source_hash_hi;
  e->source_hash_valid = (uint8_t)source_hash_valid;
  e->bound_to_asid = 1u;

  if (has_prepared && cache->prepared.page_count > 0u) {
    e->page_count = cache->prepared.page_count;
    if (e->page_count > 1u) {
      int32_t delta = 1;
      (void)page1_delta_from_bases(cache->prepared.pages[0].guest_page_base,
                                   cache->prepared.pages[1].guest_page_base,
                                   &delta);
      entry_set_page1_delta(e, delta);
    } else {
      entry_set_page1_delta(e, 0);
    }
    uint32_t p = 0u;
    for (; p < e->page_count && p < WAFEX_EXT_CACHE_MAX_PAGES; ++p) {
      e->phys_pfn[p] = cache->prepared.pages[p].phys_pfn;
      e->page_generation[p] = cache->prepared.pages[p].page_generation;
    }
  } else {
    uint64_t p0 = guest_pc & ~(WAFEX_EXT_CACHE_PAGE_SIZE - 1ull);
    uint64_t end_pc = (len > 0u) ? (guest_pc + (uint64_t)len - 1ull) : guest_pc;
    uint64_t p1 = end_pc & ~(WAFEX_EXT_CACHE_PAGE_SIZE - 1ull);
    e->page_count = (p1 > p0 && WAFEX_EXT_CACHE_MAX_PAGES >= 2u) ? 2u : 1u;
    if (e->page_count == 2u) {
      int32_t delta = 1;
      (void)page1_delta_from_bases(p0, p1, &delta);
      entry_set_page1_delta(e, delta);
    } else {
      entry_set_page1_delta(e, 0);
    }
    e->phys_pfn[0] = 0u;
    e->page_generation[0] = key_gen;
    if (cache->glue.resolve_pfn != 0) {
      (void)cache->glue.resolve_pfn(cache->glue.user_data, p0, &e->phys_pfn[0]);
    }
    if (e->page_count == 2u) {
      e->phys_pfn[1] = 0u;
      e->page_generation[1] = key_gen;
      if (cache->glue.resolve_pfn != 0) {
        (void)cache->glue.resolve_pfn(cache->glue.user_data, p1,
                                      &e->phys_pfn[1]);
      }
    }
  }
  if (has_prepared) {
    cache->prepared.valid = 0u;
  }
#if WAFEX_EXT_CACHE_BATCH_GROUPS
  e->batch_role = WAFEX_EXT_CACHE_BATCH_ROLE_SINGLE;
  if (cache->batch_next[idx] != 0u && cache->batch_active > 0u) {
    cache->batch_active -= 1u;
  }
  cache->batch_next[idx] = 0u;
#endif
  e->valid = 1u;
  if (idx >= cache->active_hi) {
    cache->active_hi = idx + 1u;
  }
  if (cache->sparse_valid != 0u) {
    if (cache->sparse_count < WAFEX_EXT_CACHE_SPARSE_FLUSH_MAX) {
      cache->sparse_slots[cache->sparse_count++] = idx;
    } else {
      cache->sparse_valid = 0u;
    }
  }
#if WAFEX_EXT_CACHE_AS_EPOCH
  cache->entry_as_epoch[idx] = cache->as_epoch;
  if (!entry_is_ro_reusable(e)) {
    non_ro_ring_record(cache, idx);
  }
#endif
  // New stream entries begin cold. Successful L1/L2 lookups set this bit;
  // Clock can then distinguish recently used blocks from install-only churn.
  e->ref_bit = 0u;
  track_entry_presence(cache, e, 1);
#if WAFEX_EXT_CACHE_PFN_IDX
  pfn_idx_add_entry(cache, idx);
#endif
#if WAFEX_EXT_CACHE_VA_IDX
  va_idx_add_entry(cache, idx);
#endif
  hash_insert_existing(cache, idx);
  pfn_hash_insert_existing(cache, idx);
  cache->active += 1u;
  cache->stats.active = cache->active;
  cache->stats.installs += 1u;
  *out_persistent = 1u;
  return WafexPersistentBlockReady;
}

void WafexExtCacheReleaseBlock(void *opaque, uint64_t handle,
                               uint64_t table_slot) {
  struct WafexExtCache *cache = (struct WafexExtCache *)opaque;
  (void)table_slot;
  if (cache == 0 || handle == 0u) {
    return;
  }
#if WAFEX_EXT_CACHE_FRAME_PFN
  if (cache->frame_cert_count != 0u) {
    uint32_t *way = frame_handle_way(cache, handle);
    if (way != 0 && *way != 0u) {
      const uint32_t n = *way - 1u;
      struct WafexExtCacheFrameCert *cert =
          &cache->frame_certs[n / WAFEX_EXT_CACHE_FRAME_WAYS]
                             [n % WAFEX_EXT_CACHE_FRAME_WAYS];
      const uint32_t idx = cert->entry_index;
      if (idx < WAFEX_EXT_CACHE_CAP && cache->entries[idx].valid &&
          cache->entries[idx].handle == handle &&
          cache->entries[idx].table_slot == cert->table_slot) {
        retire_entry(cache, idx, 0u, 0);
        maybe_rebuild_hash(cache);
        flush_pending_releases(cache);
        return;
      }
      frame_cert_erase(cache, cert);
    }
  }
#endif
  bump_epoch(cache);
  queue_release(cache, handle);
  flush_pending_releases(cache);
}

#ifndef WAFEX_EXT_CACHE_MAX_DRAIN_BATCHES
#define WAFEX_EXT_CACHE_MAX_DRAIN_BATCHES 16u
#endif

// Object-file capability marker for consumers that can supply full batches.
// A cap of one (or zero) cannot perform a second poll. No runtime use is needed.
#if WAFEX_EXT_CACHE_MAX_DRAIN_BATCHES >= 2u
const uint32_t WafexExtCacheSupportsMultiBatchDrainV1 = 1u;
#endif

// A generation change normally destroys the entire cache. An opt-in client
// may keep detached translations when complete write reports
// explain the transition. The old generation remains on each entry. Neither
// the handle path nor a prepared fingerprint can promote it to the new one.
static int can_detach_write_batch(const struct WafexExtCache *cache,
                                  uint32_t count, uint32_t overflowed,
                                  uint64_t generation) {
  if (!cache->recheck_batch || overflowed || !count ||
      count >= WAFEX_EXT_CACHE_MAX_EVENTS || generation <= cache->last_code_gen ||
      cache->need_data_cache_flush || cache->force_single_step) return 0;
  uint64_t newest_write = 0u;
  for (uint32_t i = 0u; i < count; ++i) {
    const struct WafexExtCacheInvEvent *ev = &cache->event_buf[i];
    if (!ev->seq || (i && ev->seq != cache->event_buf[i - 1u].seq + 1u))
      return 0;
    switch (ev->kind) {
    case WafexExtCacheInvAsSwitch:
    case WafexExtCacheInvUnbindAllMappings:
    case WafexExtCacheInvKernelWriteRebindable:
      break;
    case WafexExtCacheInvKernelWrite:
      // A precise PFN report in the same drain does not advance the
      // coarse generation. Retire its targets after revocation below.
      if (ev->phys_pfn == ~0ULL) return 0;
      if (ev->phys_pfn) {
        if (!ev->va_start && !ev->va_end) break;
        // A physical range is expressed in bytes, with phys_pfn naming
        // the first page only. Reject ambiguous encodings.
        if (ev->va_start >= ev->va_end ||
            ((ev->va_start | ev->va_end) & (WAFEX_EXT_CACHE_PAGE_SIZE - 1ull)) ||
            ev->va_start / WAFEX_EXT_CACHE_PAGE_SIZE != ev->phys_pfn)
          return 0;
        break;
      }
      if (ev->va_start || (ev->va_end && ev->va_end != ~0ULL)) return 0;
      newest_write = ev->seq;
      break;
    default:
      return 0;
    }
  }
  return generation == newest_write;
}

int WafexExtCacheSyncInvalidation(void *opaque, uint64_t *out_epoch,
                                  uint32_t *out_flags) {
  struct WafexExtCache *cache = (struct WafexExtCache *)opaque;
  if (out_flags != 0) {
    *out_flags = 0u;
  }
  if (cache == 0) {
    return 0;
  }
  if (cache->glue.poll_invalidation != 0) {
    uint32_t drain_iter = 0u;
    for (;;) {
      uint32_t count = 0u;
      uint32_t overflowed = 0u;
      uint64_t as_id = cache->last_as_id;
      uint64_t code_gen = cache->last_code_gen;
      if (cache->glue.poll_invalidation(
              cache->glue.user_data, cache->event_buf, WAFEX_EXT_CACHE_MAX_EVENTS,
              &count, &overflowed, &as_id, &code_gen) != 0) {
        return 0;
      }
      if (count > WAFEX_EXT_CACHE_MAX_EVENTS) {
        count = 0u;
        overflowed = 1u;
      }
      if (overflowed != 0u || count != 0u ||
          (cache->have_epoch &&
           (as_id != cache->last_as_id || code_gen != cache->last_code_gen))) {
        ++cache->invalidation_serial;
        if (cache->invalidation_serial == 0u) cache->invalidation_serial = 1u;
      }
      if (cache->have_epoch && code_gen != cache->last_code_gen) {
        if (can_detach_write_batch(cache, count, overflowed, code_gen)) {
          switch_address_space(cache, as_id);
          // All old bindings and links are already unreachable. Preserve
          // physical invalidation across AS switches and virtual aliases,
          // regardless of whether it preceded or followed the wildcard.
          for (uint32_t i = 0u; i < count; ++i) {
            const struct WafexExtCacheInvEvent *ev = &cache->event_buf[i];
            if (ev->kind != WafexExtCacheInvKernelWrite || !ev->phys_pfn) continue;
            if (ev->va_end)
              (void)WafexExtCacheInvalidatePhysRange(
                  cache, ev->phys_pfn, ev->va_end / WAFEX_EXT_CACHE_PAGE_SIZE);
            else
              (void)invalidate_phys_pfn(cache, ev->phys_pfn);
          }
          cache->detached_batches++;
        } else {
          flush_all_entries(cache, code_gen);
        }
        cache->last_as_id = as_id;
        cache->last_code_gen = code_gen;
        cache->have_epoch = 1u;
        break;
      } else if (overflowed != 0u) {
        flush_all_entries(cache, code_gen);
        cache->last_as_id = as_id;
        cache->last_code_gen = code_gen;
        cache->have_epoch = 1u;
        break;
      } else {
        uint32_t i = 0u;
        if (cache->have_epoch && as_id != cache->last_as_id) {
          // A changed address-space identity is itself an AS switch even if the
          // notification ring coalesced or omitted the explicit event. Retain
          // only immutable PFN-backed entries for later validated rebinding.
          switch_address_space(cache, as_id);
        }
        for (; i < count; ++i) {
          apply_event(cache, &cache->event_buf[i]);
        }
      }
      cache->last_as_id = as_id;
      cache->last_code_gen = code_gen;
      cache->have_epoch = 1u;
      if (count < WAFEX_EXT_CACHE_MAX_EVENTS) {
        break;
      }
      ++drain_iter;
      if (drain_iter >= WAFEX_EXT_CACHE_MAX_DRAIN_BATCHES) {
        // Fail closed after bounded drain cap so no event stays undrained.
        flush_all_entries(cache, code_gen);
        break;
      }
    }
    flush_pending_releases(cache);
  }
  if (out_epoch != 0) {
    *out_epoch = cache->epoch;
  }
  if (out_flags != 0 && cache->need_data_cache_flush != 0u) {
    *out_flags = (uint32_t)WafexPersistentNeedDataCacheFlush;
  }
  return 1;
}

void WafexExtCacheOnDataCacheFlush(void *opaque) {
  struct WafexExtCache *cache = (struct WafexExtCache *)opaque;
  if (cache == 0) {
    return;
  }
  if (cache->glue.flush_data_cache != 0) {
    cache->glue.flush_data_cache(cache->glue.user_data);
  }
  cache->need_data_cache_flush = 0u;
  cache->force_single_step = 0u;
}

int WafexExtCacheReleaseAll(void *opaque) {
  struct WafexExtCache *cache = (struct WafexExtCache *)opaque;
  if (cache == 0) {
    return 0;
  }
  flush_all_entries(cache, cache->last_code_gen);
  int ok = 1;
  if (cache->glue.release_all != 0) {
    ok = cache->glue.release_all(cache->glue.user_data);
  }
  // flush_all_entries() already bumped epoch, advanced chain_epoch, and cleared
  // all direct links; keep chain_enabled intact so post-error callers (e.g.
  // SnapshotDispatch WafexUnsupported recovery -> init[1]) stay synchronized
  // with adapter->enable_direct_chaining instead of trapping with insn=0.
  cache->prepared.valid = 0u;
  cache->need_data_cache_flush = 0u;
  cache->force_single_step = 0u;
  return ok;
}

uint32_t WafexExtCacheInvalidatePhysRange(struct WafexExtCache *cache,
                                          uint64_t phys_pfn_start,
                                          uint64_t phys_pfn_end) {
  if (cache == 0 || phys_pfn_end <= phys_pfn_start) {
    return 0u;
  }
  // Advance invalidation_serial on every direct phys-range invalidation
  // (including fast-skips) so out-of-band calls between Lookup and Compile
  // always invalidate prepared source-hash reuse (C3 W67 / C1 W93).
  ++cache->invalidation_serial;
  if (cache->invalidation_serial == 0u) cache->invalidation_serial = 1u;
  if (!pfn_presence_maybe_range(cache, phys_pfn_start, phys_pfn_end)) {
    cache->stats.phys_inval_fast_skips += 1u;
    return 0u;
  }
#if WAFEX_EXT_CACHE_PFN_IDX
  if ((phys_pfn_end - phys_pfn_start) <= WAFEX_EXT_CACHE_PRESENCE_PROBE_LIMIT) {
    uint32_t retired = 0u;
    uint64_t pfn = phys_pfn_start;
    for (; pfn < phys_pfn_end; ++pfn) {
      if (pfn == ~0ULL) continue;
      const uint32_t bucket = pfn_idx_bucket(pfn);
      uint32_t tok = cache->pfn_idx_head[bucket];
      while (tok != 0u) {
        const uint32_t node = tok - 1u;
        const uint32_t next = cache->pfn_idx_next[node];
        const uint32_t idx = node / WAFEX_EXT_CACHE_MAX_PAGES;
        const uint32_t page = node % WAFEX_EXT_CACHE_MAX_PAGES;
        struct WafexExtCacheEntry *e = &cache->entries[idx];
        if (e->valid != 0u && page < e->page_count &&
            e->phys_pfn[page] == pfn) {
          int restart = 0;
          if (e->page_count > 1u &&
              pfn_idx_bucket(e->phys_pfn[0]) == pfn_idx_bucket(e->phys_pfn[1])) {
            restart = 1;
          }
          if (retired == 0u) {
#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
            bump_chain_epoch_for_invalidation(cache);
#endif
          }
          retire_entry(cache, idx, 0u, 0);
          cache->stats.invalidations += 1u;
          cache->stats.phys_inval_evictions += 1u;
          retired += 1u;
          if (restart) {
            tok = cache->pfn_idx_head[bucket];
            continue;
          }
        }
        tok = next;
      }
    }
    if (retired > 0u) {
      cache->stats.phys_inval_scans += 1u;
      maybe_rebuild_hash(cache);
      flush_pending_releases(cache);
    } else {
      cache->stats.phys_inval_fast_skips += 1u;
    }
    return retired;
  }
#endif
#if WAFEX_EXT_CACHE_CHAIN_CAP > 0u
  bump_chain_epoch_for_invalidation(cache);
#endif
  cache->stats.phys_inval_scans += 1u;
  uint32_t retired = 0u;
  const uint32_t hi =
      cache->active_hi <= WAFEX_EXT_CACHE_CAP ? cache->active_hi
                                              : WAFEX_EXT_CACHE_CAP;
  uint32_t i = 0u;
  for (; i < hi; ++i) {
    struct WafexExtCacheEntry *e = &cache->entries[i];
    if (e->valid == 0u) {
      continue;
    }
    uint32_t p = 0u;
    int hit = 0;
    for (; p < e->page_count && p < WAFEX_EXT_CACHE_MAX_PAGES; ++p) {
      uint64_t pfn = e->phys_pfn[p];
      if (pfn != ~0ULL && pfn >= phys_pfn_start && pfn < phys_pfn_end) {
        hit = 1;
        break;
      }
    }
    if (hit) {
      retire_entry(cache, i, 0u, 0);
      cache->stats.invalidations += 1u;
      cache->stats.phys_inval_evictions += 1u;
      retired += 1u;
    }
  }
  if (retired > 0u) {
    maybe_rebuild_hash(cache);
    flush_pending_releases(cache);
  }
  return retired;
}

#if defined(WAFEX_EXT_CACHE_HAS_DISPATCH_BRIDGE) && \
    defined(WAFEX_PERSISTENT_DISPATCH_HOOKS_VERSION) && \
    (WAFEX_PERSISTENT_DISPATCH_HOOKS_VERSION >= 3u)
int WafexExtCachePrepareBlockHook(
    void *opaque, uint64_t guest_pc, unsigned source_length,
    uint32_t decoded_count, uint32_t writable_hint) {
  struct WafexExtCache *cache = (struct WafexExtCache *)opaque;
  uint32_t preserved_source = 0u;
  uint64_t source_hash_lo = 0u;
  uint64_t source_hash_hi = 0u;
  const unsigned char *preserved_source_ptr = 0;
  uint64_t preserved_source_inv_serial = 0u;
  uint8_t preserved_source_from_lookup = 0u;
  uint16_t preserved_proven_hash_len = 0u;
  if (cache == 0) {
    return 0;
  }
  if (cache->prepared.valid != 0u &&
      cache->prepared.as_id == cache->last_as_id &&
      cache->prepared.mode == 0u && cache->prepared.guest_pc == guest_pc &&
      cache->prepared.source_hash_valid != 0u &&
      cache->prepared.source_len == source_length) {
    preserved_source = 1u;
    source_hash_lo = cache->prepared.source_hash_lo;
    source_hash_hi = cache->prepared.source_hash_hi;
    preserved_source_ptr = cache->prepared.source_ptr;
    preserved_source_inv_serial = cache->prepared.source_invalidation_serial;
    preserved_source_from_lookup = cache->prepared.source_hash_from_lookup;
    preserved_proven_hash_len = cache->prepared.proven_hash_len;
  }
  uint64_t p0 = guest_pc & ~(WAFEX_EXT_CACHE_PAGE_SIZE - 1ull);
  uint64_t end_pc =
      (source_length > 0u) ? (guest_pc + (uint64_t)source_length - 1ull) : guest_pc;
  uint64_t p1 = end_pc & ~(WAFEX_EXT_CACHE_PAGE_SIZE - 1ull);
  uint32_t page_count =
      (p1 > p0 && WAFEX_EXT_CACHE_MAX_PAGES >= 2u) ? 2u : 1u;

  struct WafexExtCachePage pages[WAFEX_EXT_CACHE_MAX_PAGES];
  // C1 W129: initialize only active page slot(s) to avoid the 64 B zero loop.
  pages[0].guest_page_base = p0;
  pages[0].phys_pfn = 0u;
  pages[0].page_generation = cache->last_code_gen;
  pages[0].writable = writable_hint ? 1u : 0u;
  pages[0].reserved = 0u;
  if (cache->glue.resolve_pfn != 0) {
    (void)cache->glue.resolve_pfn(cache->glue.user_data, p0, &pages[0].phys_pfn);
  }
  if (page_count == 2u) {
    pages[1].guest_page_base = p1;
    pages[1].phys_pfn = 0u;
    pages[1].page_generation = cache->last_code_gen;
    pages[1].writable = writable_hint ? 1u : 0u;
    pages[1].reserved = 0u;
    if (cache->glue.resolve_pfn != 0) {
      (void)cache->glue.resolve_pfn(cache->glue.user_data, p1,
                                    &pages[1].phys_pfn);
    }
  }
  if (!WafexExtCachePrepareBlock(cache, cache->last_as_id, 0u, guest_pc,
                                 cache->last_code_gen, pages, page_count,
                                 decoded_count, writable_hint,
                                 cache->need_data_cache_flush)) {
    return 0;
  }
  if (preserved_source != 0u) {
    cache->prepared.source_len = source_length;
    cache->prepared.source_hash_valid = 1u;
    cache->prepared.source_hash_lo = source_hash_lo;
    cache->prepared.source_hash_hi = source_hash_hi;
    cache->prepared.source_ptr = preserved_source_ptr;
    cache->prepared.source_invalidation_serial = preserved_source_inv_serial;
    cache->prepared.source_hash_from_lookup = preserved_source_from_lookup;
    cache->prepared.proven_hash_len = preserved_proven_hash_len;
  }
  return 1;
}

int WafexExtCacheCompileSnapshotHook(
    void *opaque, uint64_t guest_pc, const unsigned char *guest_bytes,
    unsigned guest_length, unsigned *out_decoded_count,
    unsigned char *wasm_bytes, unsigned wasm_capacity, unsigned limit) {
  struct WafexExtCache *cache = (struct WafexExtCache *)opaque;
  if (out_decoded_count != 0) {
    *out_decoded_count = 0u;
  }
  if (cache == 0 || cache->glue.compile_snapshot == 0 || guest_bytes == 0 ||
      guest_length == 0u || wasm_bytes == 0 || wasm_capacity == 0u ||
      out_decoded_count == 0) {
    return WafexSnapshotCompileError;
  }
  uint32_t decoded = 0u;
  int compiled = cache->glue.compile_snapshot(
      cache->glue.user_data, guest_pc, guest_bytes, guest_length, limit,
      &decoded, wasm_bytes, wasm_capacity);
  if (compiled == -1) {
    cache->stats.need_pages += 1u;
    return WafexSnapshotCompileNeedPage;
  }
#if defined(WAFEX_EXT_CACHE_HAS_DISPATCH_BRIDGE) && \
    defined(WAFEX_PERSISTENT_DISPATCH_HOOKS_VERSION) && \
    (WAFEX_PERSISTENT_DISPATCH_HOOKS_VERSION >= 3u)
  if (compiled == WafexSnapshotCompileNeedBranchPage) {
    if (decoded == 0u) {
      cache->stats.need_pages += 1u;
      return WafexSnapshotCompileNeedBranchPage;
    }
    cache->stats.compile_errors += 1u;
    return WafexSnapshotCompileError;
  }
#endif
  if (compiled <= 0 || (unsigned)compiled > wasm_capacity || decoded == 0u ||
      (limit > 0u && decoded > limit)) {
    cache->stats.compile_errors += 1u;
    return WafexSnapshotCompileError;
  }
  cache->stats.compiles += 1u;
  if (cache->prepared.valid == 0u ||
      cache->prepared.guest_pc != guest_pc ||
      cache->prepared.source_hash_valid == 0u ||
      cache->prepared.source_hash_from_lookup == 0u ||
      cache->prepared.source_len != guest_length ||
      cache->prepared.source_ptr != guest_bytes ||
      cache->prepared.source_invalidation_serial != cache->invalidation_serial) {
    (void)WafexExtCacheRecordPreparedSource(cache, guest_pc, guest_bytes,
                                            guest_length);
  }
  if (cache->prepared.valid != 0u &&
      cache->prepared.guest_pc == guest_pc) {
    cache->prepared.block_count = decoded;
  }
  *out_decoded_count = decoded;
  return compiled;
}

uint64_t WafexExtCacheTakeEvictionsHook(void *opaque) {
  struct WafexExtCache *cache = (struct WafexExtCache *)opaque;
  if (cache == 0) {
    return 0u;
  }
  uint64_t cur = cache->stats.evictions;
  uint64_t delta = cur >= cache->last_reported_evictions
                       ? (cur - cache->last_reported_evictions)
                       : 0u;
  cache->last_reported_evictions = cur;
  return delta;
}
#endif
