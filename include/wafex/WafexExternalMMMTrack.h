// SPDX-License-Identifier: MIT
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
#define WAFEX_MTRACK_ABI_STATIC_ASSERT static_assert
extern "C" {
#else
#define WAFEX_MTRACK_ABI_STATIC_ASSERT _Static_assert
#endif

#define WAFEX_EXTERNALMM_MTRACK_ABI_V1 1u
#define WAFEX_MTRACK_MAX_PAGES 2u

typedef uint32_t WafexExternalMMPageFlagsV1;
enum {
  WAFEX_MTRACK_PAGE_TRANSIENT = 0u,
  WAFEX_MTRACK_PAGE_CODE_GUARD = 1u << 0,
  WAFEX_MTRACK_PAGE_WRITE_PENDING = 1u << 1,
};

/* Fixed-width wire descriptor; generations are monotonic and never wrap. */
typedef struct WafexExternalMMPageDescV1 {
  uint64_t asid;
  uint64_t va_page;
  uint64_t phys_pfn;
  uint64_t mapping_gen;
  uint64_t content_gen;
  uint32_t flags;
  uint32_t reserved;
} WafexExternalMMPageDescV1;

typedef uint32_t WafexExternalMMGuardResultV1;
enum {
  WAFEX_MTRACK_GUARD_RETRY_ONCE = 0u,
  WAFEX_MTRACK_GUARD_TRANSIENT = 1u,
  WAFEX_MTRACK_GUARD_REJECT = 2u,
};

typedef uint32_t WafexExternalMMAccessKindV1;
enum {
  WAFEX_MTRACK_ACCESS_INVALID = 0u,
  WAFEX_MTRACK_ACCESS_SCALAR = 1u,
  WAFEX_MTRACK_ACCESS_VECTOR = 2u,
  WAFEX_MTRACK_ACCESS_ATOMIC = 3u,
  WAFEX_MTRACK_ACCESS_MEMOP = 4u,
  WAFEX_MTRACK_ACCESS_KERNEL = 5u,
};

typedef uint32_t WafexExternalMMDispatchStatusV1;
enum {
  WAFEX_MTRACK_DISPATCH_DISABLED = 0u,
  WAFEX_MTRACK_DISPATCH_TRANSIENT = 1u,
  WAFEX_MTRACK_DISPATCH_GUARDED = 2u,
  WAFEX_MTRACK_DISPATCH_RETRY = 3u,
  WAFEX_MTRACK_DISPATCH_ERROR = 4u,
};

/* Caller-owned diagnostic counters for one watched guest PC. A zero guest_pc
 * disables the watch. The dispatcher checks it before the writable/cache
 * filter and immediately before invoking the selected block function. */
typedef struct WafexExternalMMWatchedPCCountsV1 {
  uint64_t guest_pc;
  uint64_t common_entry_dispatches;
  uint64_t actual_block_invocations;
} WafexExternalMMWatchedPCCountsV1;

typedef uint32_t WafexExternalMMValidationPhaseV1;
enum {
  WAFEX_MTRACK_VALIDATE_AFTER_FETCH = 1u,
  WAFEX_MTRACK_VALIDATE_AFTER_COMPILE = 2u,
  WAFEX_MTRACK_VALIDATE_BEFORE_ENTRY = 3u,
};

/* Optional reason-tagged invalidation counters. These live in a separate
 * size/version-tagged record so existing MTrack wire layouts do not move. */
#define WAFEX_MTRACK_INVALIDATION_STATS_ABI_V1 1u
#define WAFEX_MTRACK_INVALIDATION_REASON_COUNT 5u
typedef uint32_t WafexExternalMMInvalidationReasonV1;
enum {
  WAFEX_MTRACK_INVALIDATION_UNKNOWN = 0u,
  WAFEX_MTRACK_INVALIDATION_RANGE = 1u,
  WAFEX_MTRACK_INVALIDATION_GUARDED_WRITE = 2u,
  WAFEX_MTRACK_INVALIDATION_KERNEL_WRITE = 3u,
  WAFEX_MTRACK_INVALIDATION_MAPPING_CHANGE = 4u,
};

typedef struct WafexExternalMMInvalidationStatsV1 {
  uint32_t struct_size;
  uint32_t abi_version;
  uint64_t calls_by_reason[WAFEX_MTRACK_INVALIDATION_REASON_COUNT];
  uint64_t blocks_by_reason[WAFEX_MTRACK_INVALIDATION_REASON_COUNT];
  uint64_t skipped_untracked_notifications;
  uint64_t inbound_tail_links_severed;
  uint64_t tail_epoch_bumps;
} WafexExternalMMInvalidationStatsV1;

/* Versioned metadata avoids extending legacy callback buffers. */
typedef struct WafexExternalMMBlockMetadataV1 {
  uint32_t struct_size;
  uint32_t abi_version;
  uint32_t page_count;
  uint32_t effective_writable;
  uint32_t need_data_cache_flush;
  uint32_t reserved;
  uint64_t asid;
  uint64_t mode;
  uint64_t global_code_gen;
  WafexExternalMMPageDescV1 pages[WAFEX_MTRACK_MAX_PAGES];
} WafexExternalMMBlockMetadataV1;

/* describe_page: 1 complete current descriptor, 0 transient/unsupported,
 * -1 mapping changed. cpu is an opaque KWFEX CPU/frame context pointer. */
int32_t kwfex_code_describe_page_v1(
    void *cpu, uint64_t va, WafexExternalMMPageDescV1 *out_desc);

/* va/store_len describe the complete span. KWFEX must validate every page
 * before returning a token or TRANSIENT; REJECT leaves guest bytes untouched. */
WafexExternalMMGuardResultV1 kwfex_code_write_begin_v1(
    void *cpu, uint64_t asid, uint64_t va, uint64_t pfn,
    uint64_t mapping_gen, uint64_t content_gen, uint32_t store_len,
    uint32_t access_kind, uint64_t *out_token);

WafexExternalMMGuardResultV1 kwfex_code_write_commit_v1(
    void *cpu, uint64_t token, uint64_t asid, uint64_t va, uint64_t pfn,
    uint64_t mapping_gen, uint32_t written_len, uint32_t access_kind);

/* Executor-only opt-in. Compiler codegen mode is separately set by the
 * snapshot request bit and cannot be changed after the first compile. */
int WafexSetExternalMMMTrackEnabledV1(uint32_t enabled);
uint32_t WafexExternalMMMTrackEnabledV1(void);

#ifdef __cplusplus
}
static_assert(sizeof(WafexExternalMMPageDescV1) == 48,
              "MTrack page descriptor must remain 48 bytes");
static_assert(offsetof(WafexExternalMMPageDescV1, asid) == 0, "asid offset changed");
static_assert(offsetof(WafexExternalMMPageDescV1, va_page) == 8, "va_page offset changed");
static_assert(offsetof(WafexExternalMMPageDescV1, phys_pfn) == 16, "phys_pfn offset changed");
static_assert(offsetof(WafexExternalMMPageDescV1, mapping_gen) == 24, "mapping_gen offset changed");
static_assert(offsetof(WafexExternalMMPageDescV1, content_gen) == 32, "content_gen offset changed");
static_assert(offsetof(WafexExternalMMPageDescV1, flags) == 40, "flags offset changed");
static_assert(offsetof(WafexExternalMMPageDescV1, reserved) == 44, "reserved offset changed");
static_assert(sizeof(WafexExternalMMBlockMetadataV1) == 144,
              "MTrack block metadata must remain 144 bytes");
static_assert(offsetof(WafexExternalMMBlockMetadataV1, pages) == 48,
              "MTrack page array offset changed");
static_assert(sizeof(WafexExternalMMWatchedPCCountsV1) == 24,
              "watched-PC counter ABI must remain 24 bytes");
static_assert(offsetof(WafexExternalMMWatchedPCCountsV1, guest_pc) == 0,
              "watched PC offset changed");
static_assert(offsetof(WafexExternalMMWatchedPCCountsV1, common_entry_dispatches) == 8,
              "common-entry counter offset changed");
static_assert(offsetof(WafexExternalMMWatchedPCCountsV1, actual_block_invocations) == 16,
              "actual-invocation counter offset changed");
#else
_Static_assert(sizeof(WafexExternalMMPageDescV1) == 48,
               "MTrack page descriptor must remain 48 bytes");
_Static_assert(offsetof(WafexExternalMMPageDescV1, asid) == 0, "asid offset changed");
_Static_assert(offsetof(WafexExternalMMPageDescV1, va_page) == 8, "va_page offset changed");
_Static_assert(offsetof(WafexExternalMMPageDescV1, phys_pfn) == 16, "phys_pfn offset changed");
_Static_assert(offsetof(WafexExternalMMPageDescV1, mapping_gen) == 24, "mapping_gen offset changed");
_Static_assert(offsetof(WafexExternalMMPageDescV1, content_gen) == 32, "content_gen offset changed");
_Static_assert(offsetof(WafexExternalMMPageDescV1, flags) == 40, "flags offset changed");
_Static_assert(offsetof(WafexExternalMMPageDescV1, reserved) == 44, "reserved offset changed");
_Static_assert(sizeof(WafexExternalMMBlockMetadataV1) == 144,
               "MTrack block metadata must remain 144 bytes");
_Static_assert(offsetof(WafexExternalMMBlockMetadataV1, pages) == 48,
               "MTrack page array offset changed");
_Static_assert(sizeof(WafexExternalMMWatchedPCCountsV1) == 24,
               "watched-PC counter ABI must remain 24 bytes");
_Static_assert(offsetof(WafexExternalMMWatchedPCCountsV1, guest_pc) == 0,
               "watched PC offset changed");
_Static_assert(offsetof(WafexExternalMMWatchedPCCountsV1, common_entry_dispatches) == 8,
               "common-entry counter offset changed");
_Static_assert(offsetof(WafexExternalMMWatchedPCCountsV1, actual_block_invocations) == 16,
               "actual-invocation counter offset changed");
#endif

WAFEX_MTRACK_ABI_STATIC_ASSERT(WAFEX_MTRACK_GUARD_RETRY_ONCE == 0u, "wire retry value changed");
WAFEX_MTRACK_ABI_STATIC_ASSERT(WAFEX_MTRACK_GUARD_TRANSIENT == 1u, "wire transient value changed");
WAFEX_MTRACK_ABI_STATIC_ASSERT(WAFEX_MTRACK_GUARD_REJECT == 2u, "wire reject value changed");
WAFEX_MTRACK_ABI_STATIC_ASSERT(WAFEX_MTRACK_ACCESS_INVALID == 0u, "wire invalid access value changed");
WAFEX_MTRACK_ABI_STATIC_ASSERT(WAFEX_MTRACK_ACCESS_SCALAR == 1u, "wire scalar access value changed");
WAFEX_MTRACK_ABI_STATIC_ASSERT(WAFEX_MTRACK_ACCESS_VECTOR == 2u, "wire vector access value changed");
WAFEX_MTRACK_ABI_STATIC_ASSERT(WAFEX_MTRACK_ACCESS_ATOMIC == 3u, "wire atomic access value changed");
WAFEX_MTRACK_ABI_STATIC_ASSERT(WAFEX_MTRACK_ACCESS_MEMOP == 4u, "wire memop access value changed");
WAFEX_MTRACK_ABI_STATIC_ASSERT(WAFEX_MTRACK_ACCESS_KERNEL == 5u, "wire kernel access value changed");
WAFEX_MTRACK_ABI_STATIC_ASSERT(sizeof(WafexExternalMMInvalidationStatsV1) == 112u,
                               "MTrack invalidation stats v1 size changed");
WAFEX_MTRACK_ABI_STATIC_ASSERT(offsetof(WafexExternalMMInvalidationStatsV1,
                                       calls_by_reason) == 8u,
                               "MTrack invalidation calls offset changed");
WAFEX_MTRACK_ABI_STATIC_ASSERT(offsetof(WafexExternalMMInvalidationStatsV1,
                                       blocks_by_reason) == 48u,
                               "MTrack invalidation blocks offset changed");
#undef WAFEX_MTRACK_ABI_STATIC_ASSERT
