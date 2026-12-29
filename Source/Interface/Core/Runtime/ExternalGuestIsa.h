// SPDX-License-Identifier: MIT
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Guest ISA identifiers packed into the upper bits of ExternalCodeCache's
// existing uint32_t mode key so multi-arch blocks share one cache table
// without ABI changes or key collisions.
enum WafexGuestIsa {
  WafexGuestIsaX86_64 = 0,
  WafexGuestIsaArm64 = 1,
  WafexGuestIsaRiscV64 = 2,
};

#define WAFEX_GUEST_ISA_MODE_MASK 0xffu
#define WAFEX_GUEST_ISA_SHIFT 8u

// Pack (isa, mode) into ExternalCodeCache's uint32_t mode key.
// Invariant: WafexExtCachePackIsaMode(WafexGuestIsaX86_64, 0) == 0u.
static inline uint32_t WafexExtCachePackIsaMode(uint32_t isa, uint32_t mode) {
  return (isa << WAFEX_GUEST_ISA_SHIFT) | (mode & WAFEX_GUEST_ISA_MODE_MASK);
}

static inline uint32_t WafexExtCacheUnpackIsa(uint32_t packed) {
  return packed >> WAFEX_GUEST_ISA_SHIFT;
}

static inline uint32_t WafexExtCacheUnpackMode(uint32_t packed) {
  return packed & WAFEX_GUEST_ISA_MODE_MASK;
}

// Pack (isa, dispatch_mode_and_flags) into SnapshotCompiler Request.dispatch
// without altering sizeof(Request) or offsetof(Request, bytes) == 24:
//   bits  0..7 : dispatch mode (0, 1, 2)
//   bit   8    : WAFEX_SNAPSHOT_FLAG_TAIL_CHAINING (0x100)
//   bit   9    : WAFEX_SNAPSHOT_FLAG_MEM32_TABLE32 (0x200)
//   bits 16..23: WafexGuestIsa (0 = X86_64, 1 = Arm64, 2 = RiscV64)
// Invariant: WafexSnapshotPackDispatch(WafexGuestIsaX86_64, m) == m (for m <= 0xffff).
#define WAFEX_SNAPSHOT_DISPATCH_MODE_MASK 0x00ffu
#define WAFEX_SNAPSHOT_FLAG_TAIL_CHAINING 0x0100u
#define WAFEX_SNAPSHOT_FLAG_MEM32_TABLE32 0x0200u
#define WAFEX_SNAPSHOT_FLAG_HOIST_FASTMEM 0x0400u
#define WAFEX_SNAPSHOT_FLAG_ELIDE_STRAIGHTLINE_BUDGET_CHECK 0x0800u
#define WAFEX_SNAPSHOT_FLAG_MULTIBLOCK    0x1000u
#define WAFEX_SNAPSHOT_FLAG_INLINE_TLB    0x2000u
#define WAFEX_SNAPSHOT_FLAG_COMPAT32      0x4000u
#define WAFEX_SNAPSHOT_FLAG_SKIP_OPERATIONS 0x8000u
// Opt-in v1.9.38 flag (bit 24; preserves bits 16..23 WafexGuestIsa).
#define WAFEX_SNAPSHOT_FLAG_BRANCH_PAGE 0x01000000u
// Opt-in compiler-local MTrack codegen mode; mode is immutable for one
// compiler instance and cannot be enabled by the separate executor Wasm.
#define WAFEX_SNAPSHOT_FLAG_EXTERNALMM_MTRACK_CODEGEN 0x02000000u
// Opt-in Stage 2 on top of MTrack codegen. This has a separate compiler/cache
// mode so multi-instruction guarded blocks cannot share Stage 1 or OFF output.
#define WAFEX_SNAPSHOT_FLAG_EXTERNALMM_MTRACK_STAGE2 0x04000000u
#define WAFEX_SNAPSHOT_ISA_SHIFT 16u
#define WAFEX_SNAPSHOT_ISA_MASK 0xffu

static inline uint32_t WafexSnapshotPackDispatch(uint32_t isa, uint32_t dispatch_mode_and_flags) {
  return ((isa & WAFEX_SNAPSHOT_ISA_MASK) << WAFEX_SNAPSHOT_ISA_SHIFT) |
         (dispatch_mode_and_flags &
          (0xffffu | WAFEX_SNAPSHOT_FLAG_BRANCH_PAGE |
           WAFEX_SNAPSHOT_FLAG_EXTERNALMM_MTRACK_CODEGEN |
           WAFEX_SNAPSHOT_FLAG_EXTERNALMM_MTRACK_STAGE2));
}

static inline uint32_t WafexSnapshotUnpackIsa(uint32_t packed_dispatch) {
  return (packed_dispatch >> WAFEX_SNAPSHOT_ISA_SHIFT) & WAFEX_SNAPSHOT_ISA_MASK;
}

static inline uint32_t WafexSnapshotUnpackDispatchMode(uint32_t packed_dispatch) {
  return packed_dispatch & WAFEX_SNAPSHOT_DISPATCH_MODE_MASK;
}

static inline int WafexSnapshotIsArchSupported(uint32_t isa) {
  return (isa == WafexGuestIsaX86_64 || isa == WafexGuestIsaArm64) ? 1 : 0;
}

#ifdef __cplusplus
}
#endif
