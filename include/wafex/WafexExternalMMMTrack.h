// SPDX-License-Identifier: MIT
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WAFEX_EXTERNALMM_MTRACK_ABI_V1 1u
#define WAFEX_MTRACK_MAX_PAGES 2u

enum WafexMTrackPageFlags {
  /* No persistent proof is present. This is the fail-closed default. */
  WAFEX_MTRACK_PAGE_TRANSIENT = 0u,
  WAFEX_MTRACK_PAGE_CODE_GUARD = 1u << 0,
  WAFEX_MTRACK_PAGE_WRITE_PENDING = 1u << 1,
};

/* Fixed-width page identity and generations shared with KWFEX ABI v1. */
struct WafexMTrackPageDescV1 {
  uint64_t asid;
  uint64_t va_page;
  uint64_t phys_pfn;
  uint64_t mapping_gen;
  uint64_t content_gen;
  uint32_t flags;
  uint32_t reserved;
};

enum WafexMTrackGuardResult {
  KWFEX_GUARD_RETRY_ONCE = 0,
  KWFEX_GUARD_TRANSIENT = 1,
  KWFEX_GUARD_REJECT = 2,
};

enum WafexMTrackAccessKind {
  WAFEX_MTRACK_ACCESS_SCALAR = 1u,
  WAFEX_MTRACK_ACCESS_VECTOR = 2u,
  WAFEX_MTRACK_ACCESS_ATOMIC = 3u,
  WAFEX_MTRACK_ACCESS_BULK = 4u,
};

enum WafexMTrackDispatchStatus {
  WAFEX_MTRACK_DISPATCH_DISABLED = 0,
  WAFEX_MTRACK_DISPATCH_TRANSIENT = 1,
  WAFEX_MTRACK_DISPATCH_GUARDED = 2,
  WAFEX_MTRACK_DISPATCH_RETRY = 3,
  WAFEX_MTRACK_DISPATCH_ERROR = 4,
};

enum WafexMTrackValidationPhase {
  WAFEX_MTRACK_VALIDATE_AFTER_FETCH = 1u,
  WAFEX_MTRACK_VALIDATE_AFTER_COMPILE = 2u,
  WAFEX_MTRACK_VALIDATE_BEFORE_ENTRY = 3u,
};

/* Versioned metadata avoids extending the legacy 32-byte WafexExtCachePage
 * or the legacy describe_block callback's output buffer. */
struct WafexMTrackBlockMetadataV1 {
  uint32_t struct_size;
  uint32_t abi_version;
  uint32_t page_count;
  uint32_t effective_writable;
  uint32_t need_data_cache_flush;
  uint32_t reserved;
  uint64_t asid;
  uint64_t mode;
  uint64_t global_code_gen;
  struct WafexMTrackPageDescV1 pages[WAFEX_MTRACK_MAX_PAGES];
};

/* KWFEX supplies these weakly linked entry points. cpu is an opaque KWFEX
 * CPU/frame context pointer. describe_page returns 1 for a complete current
 * descriptor, 0 for transient/unsupported, and -1 when the mapping changed. */
int kwfex_code_describe_page_v1(
    void *cpu, uint64_t va, struct WafexMTrackPageDescV1 *out_desc);

/* va is the first byte of the complete store span. pfn and generations name
 * the page containing va; KWFEX must inspect every page covered by store_len.
 * A one-store token is valid only when the complete store fits the proven
 * mapping. Cross-page or bulk uncertainty must return TRANSIENT or REJECT. */
enum WafexMTrackGuardResult kwfex_code_write_begin(
    void *cpu, uint64_t asid, uint64_t va, uint64_t pfn,
    uint64_t mapping_gen, uint64_t content_gen, uint32_t store_len,
    uint32_t access_kind, uint64_t *out_token);

enum WafexMTrackGuardResult kwfex_code_write_commit(
    void *cpu, uint64_t token, uint64_t asid, uint64_t va, uint64_t pfn,
    uint64_t mapping_gen, uint32_t written_len, uint32_t access_kind);

/* Runtime opt-in. Disabled by default; enable succeeds only when all three
 * KWFEX write-guard callbacks are linked into the current process. */
int WafexSetExternalMMMTrackEnabledV1(uint32_t enabled);
uint32_t WafexExternalMMMTrackEnabledV1(void);

#ifdef __cplusplus
}

static_assert(sizeof(WafexMTrackPageDescV1) == 48,
              "WafexMTrackPageDescV1 must remain 48 bytes");
static_assert(offsetof(WafexMTrackPageDescV1, flags) == 40,
              "WafexMTrackPageDescV1 flags offset changed");
static_assert(sizeof(WafexMTrackBlockMetadataV1) == 144,
              "WafexMTrackBlockMetadataV1 must remain 144 bytes");
#else
_Static_assert(sizeof(struct WafexMTrackPageDescV1) == 48,
               "WafexMTrackPageDescV1 must remain 48 bytes");
_Static_assert(offsetof(struct WafexMTrackPageDescV1, flags) == 40,
               "WafexMTrackPageDescV1 flags offset changed");
_Static_assert(sizeof(struct WafexMTrackBlockMetadataV1) == 144,
               "WafexMTrackBlockMetadataV1 must remain 144 bytes");
#endif
