// SPDX-License-Identifier: MIT
// wafex-owned CIR3/JIT block-entry selection & promotion sidecar (H3 W329).
//
// Architectural boundary:
//   - wafex owns: block-entry CIR-vs-JIT selection, bounded sidecar cache,
//     promotion threshold, counter telemetry, and ordinary CALL/JMP dispatch
//     inside SnapshotDispatch.c (zero signal-redirect hacks).
//   - kwfex (or any host) owns ONLY: executable page authorization (non-zero
//     PFN0/PFN1, RX !W, no active/pending write alias, full guest-byte check)
//     and invalidation events / live (asid, code_gen, direct_link_epoch).
//
// Strictly zero-libc, zero-globals, default-OFF (WAFEX_EXPERIMENTAL_CIR_SIDECAR=0).
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "SnapshotDispatch.h"
#include "SnapshotFrame.h"
#include "../Interpreter/ColdIR2BExecute.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef WAFEX_CIR_SIDECAR_CAP
#define WAFEX_CIR_SIDECAR_CAP 256u
#endif
#if WAFEX_CIR_SIDECAR_CAP < 2u || (WAFEX_CIR_SIDECAR_CAP & (WAFEX_CIR_SIDECAR_CAP - 1u)) != 0u
#error "WAFEX_CIR_SIDECAR_CAP must be a power of 2 >= 2"
#endif
#define WAFEX_CIR_SIDECAR_HASH_CAP (WAFEX_CIR_SIDECAR_CAP * 2u)
#define WAFEX_CIR_SIDECAR_HASH_MASK (WAFEX_CIR_SIDECAR_HASH_CAP - 1u)
#define WAFEX_CIR_SIDECAR_PFN_HASH_CAP (WAFEX_CIR_SIDECAR_CAP)
#define WAFEX_CIR_SIDECAR_PFN_HASH_MASK (WAFEX_CIR_SIDECAR_PFN_HASH_CAP - 1u)
#define WAFEX_CIR_SIDECAR_SLOT_NONE 0xffffffffu
#define WAFEX_CIR_SIDECAR_BLOB_MAX 2088u
#define WAFEX_CIR_SIDECAR_GUEST_MAX 256u
#define WAFEX_CIR_SIDECAR_MIN_BLOB 40u
#define WAFEX_CIR_SIDECAR_MAX_STEP 256u
#define WAFEX_CIR_SIDECAR_STATUS_OK 0u
#define WAFEX_CIR_SIDECAR_STATUS_ROLLBACK_FAILED 27u
#ifndef WAFEX_CIR_GHOST_CAP
#define WAFEX_CIR_GHOST_CAP 256u
#endif
#define WAFEX_CIR_GHOST_WAYS 4u
#define WAFEX_CIR_GHOST_SET_COUNT (WAFEX_CIR_GHOST_CAP / WAFEX_CIR_GHOST_WAYS)
#define WAFEX_CIR_GHOST_SET_MASK (WAFEX_CIR_GHOST_SET_COUNT - 1u)
#if WAFEX_CIR_GHOST_CAP < WAFEX_CIR_GHOST_WAYS || \
    (WAFEX_CIR_GHOST_CAP & (WAFEX_CIR_GHOST_CAP - 1u)) != 0u
#error "WAFEX_CIR_GHOST_CAP must be a power of 2 >= WAFEX_CIR_GHOST_WAYS"
#endif
#ifndef WAFEX_CIR_CHURN_CAP
#define WAFEX_CIR_CHURN_CAP 8192u
#endif
#define WAFEX_CIR_CHURN_MASK (WAFEX_CIR_CHURN_CAP - 1u)
#if (WAFEX_CIR_CHURN_CAP & WAFEX_CIR_CHURN_MASK) != 0u
#error "WAFEX_CIR_CHURN_CAP must be a power of 2"
#endif

enum WafexCirStepResult {
    WAFEX_CIR_STEP_FALLBACK_JIT = 0,
    WAFEX_CIR_STEP_EXECUTED = 1,
    WAFEX_CIR_STEP_FATAL = 2,
    WAFEX_CIR_STEP_HANDOFF_JIT = 3,
};

#define WAFEX_CIR_JIT_HINT_CAP 1024u
#define WAFEX_CIR_JIT_HINT_MASK (WAFEX_CIR_JIT_HINT_CAP - 1u)
struct WafexCirJitHint {
    uint64_t asid;
    uint64_t epoch;
    uint64_t pc;
    uint64_t handle;
    uint64_t table_slot;
    uint32_t count;
    uint32_t mode;
    void *fn;
};

/* Authoritative ABI types live in ColdIR2BExecute.h; aliases keep legacy
 * `struct WafexCir*Mirror` spellings identical in both C11 and C++20. */
#define WafexCirMemOpsMirror WafexColdIRMemOps
#define WafexCirExecResultMirror WafexColdIR2BResult

typedef int (*WafexCirExecFn)(uint8_t *frame, size_t frame_size,
                              const uint8_t *buf, size_t buf_len,
                              uint32_t budget,
                              const struct WafexCirMemOpsMirror *mem_ops,
                              struct WafexCirExecResultMirror *out_result);

/* Slim page-authorization & invalidation-event contract supplied by kwfex.
 * kwfex holds NO CIR policy table and NO promotion threshold. */
struct WafexCirPageAuthOps {
    void *ctx;
    /* Drain invalidation events and return live (asid, code_gen, link_epoch).
     * Returns 1 on success, 0 if context is unavailable/fail-closed. */
    int (*sync_and_get_epoch)(void *ctx,
                              uint64_t *out_asid,
                              uint64_t *out_code_gen,
                              uint64_t *out_link_epoch);
    /* Verify real executable page(s) for [pc, pc + guest_len):
     *   - non-zero pfn0 (and pfn1 for cross-page blocks),
     *   - RX !W with no active/pending write alias,
     *   - ALL guest_len live bytes match expected_bytes (when non-NULL),
     *   - live pfn0 == expected_pfn0 (when expected_pfn0 != 0).
     * Returns 1 iff authorized; 0 otherwise (fail-closed). */
    int (*authorize_exec_block)(void *ctx,
                                uint64_t pc,
                                uint32_t guest_len,
                                const uint8_t *expected_bytes,
                                uint64_t expected_pfn0,
                                uint64_t expected_pfn1,
                                uint64_t *out_pfn0,
                                uint64_t *out_pfn1);
    struct WafexCirMemOpsMirror mem_ops;
    /* Optional override for testing; when NULL calls WafexColdIR2BExecute(). */
    WafexCirExecFn exec_fn;
    /* Optional strict-rebind experiment hooks. Rebinding stays unavailable
     * unless both are supplied by the host. */
    int (*get_coarse_code_gen)(void *ctx, uint64_t *out_coarse_code_gen);
    int (*strict_rebind_allowed)(void *ctx);
};

#ifndef WAFEX_CIR_SRC_FIXTURE
#define WAFEX_CIR_SRC_FIXTURE      0u /* Transport-only test fixture (never counts as real FEX export). */
#define WAFEX_CIR_SRC_REAL_FEX_IR  1u /* Emitted by FEX GenerateIR -> TryExportColdIR3Region. */
#endif
#define WAFEX_CIR_FMT_CIR3         3u
#define WAFEX_CIR_FMT_CIR4         4u
#define WAFEX_CIR4_HDR_BYTES       24u
#define WAFEX_CIR4_BLK_BYTES       24u
#define WAFEX_CIR4_REC_BYTES       16u
#define WAFEX_CIR4_MAX_RECS        128u
/* WAFEX_CIR4_MAX_BLOCKS, WAFEX_CIR4_MAX_STEPS, WAFEX_CIR4_HDR_FLAG_SAFE_PRED
 * come solely from ColdIR2BExecute.h enums. */

struct WafexCirSidecarRecord {
    uint8_t valid;
    uint8_t promoted;
    uint8_t has_guest_bytes;
    uint8_t source_kind; /* WAFEX_CIR_SRC_FIXTURE or WAFEX_CIR_SRC_REAL_FEX_IR */
    uint8_t has_pfn1;
    uint8_t format;      /* WAFEX_CIR_FMT_CIR3 or WAFEX_CIR_FMT_CIR4 */
    uint8_t clock_ref;   /* Second-chance clock reference bit (hit or promoted). */
    uint8_t pad0;
    uint32_t hits;
    uint32_t guest_len;
    uint32_t blob_len;
    uint32_t guest_insns;
    /* Intrusive doubly-linked PFN bucket links for O(bucket) PFN invalidation. */
    uint32_t pfn0_prev;
    uint32_t pfn0_next;
    uint32_t pfn1_prev;
    uint32_t pfn1_next;
    uint64_t pc;
    uint64_t asid;
    uint64_t code_gen;
    uint64_t link_epoch;
    uint64_t coarse_code_gen;
    uint64_t pfn0;
    uint64_t pfn1;
    uint8_t guest_bytes[WAFEX_CIR_SIDECAR_GUEST_MAX];
    uint8_t blob[WAFEX_CIR_SIDECAR_BLOB_MAX];
};

enum WafexCirPreExecAuthRejectReason {
    WAFEX_CIR_PREEXEC_AUTH_REJECT_NONE = 0u,
    WAFEX_CIR_PREEXEC_AUTH_REJECT_ASID = 1u,
    WAFEX_CIR_PREEXEC_AUTH_REJECT_CODE_GEN = 2u,
    WAFEX_CIR_PREEXEC_AUTH_REJECT_LINK_EPOCH = 3u,
    WAFEX_CIR_PREEXEC_AUTH_REJECT_INVALID_PFN = 4u,
    WAFEX_CIR_PREEXEC_AUTH_REJECT_SNAPSHOT_MISSING = 5u,
    WAFEX_CIR_PREEXEC_AUTH_REJECT_SNAPSHOT_SHORT = 6u,
    WAFEX_CIR_PREEXEC_AUTH_REJECT_GUEST_BYTES_CHANGED = 7u,
    WAFEX_CIR_PREEXEC_AUTH_REJECT_PTE_AUTH_FAILED = 8u,
    WAFEX_CIR_PREEXEC_AUTH_REJECT_PFN_MISMATCH = 9u,
    WAFEX_CIR_PREEXEC_AUTH_REJECT_OTHER = 10u,
    WAFEX_CIR_PREEXEC_AUTH_REJECT_REASON_COUNT = 11u,
};

struct WafexCirSidecarStats {
    uint64_t records_registered;
    uint64_t real_fex_cir_exports;    /* Strictly CIR3 source_kind == WAFEX_CIR_SRC_REAL_FEX_IR */
    uint64_t real_fex_cir4_exports;   /* Strictly CIR4 SAFE_PRED source_kind == WAFEX_CIR_SRC_REAL_FEX_IR */
    uint64_t fixture_cir_exports;     /* Strictly source_kind == WAFEX_CIR_SRC_FIXTURE */
    uint64_t blocks_executed;
    uint64_t insns_executed;
    uint64_t cir4_blocks_executed;    /* Multi-block CIR4 executions through ColdIR2BExecute */
    uint64_t cir4_insns_executed;     /* Multi-block CIR4 retired guest instructions */
    uint64_t promote_requests;
    uint64_t promoted_entries;        /* Incremented ONLY after real JIT install succeeds */
    uint64_t postra_ir_replay_hits;   /* Bounded SMC-safe Post-RA IR replay hits on promote */
    uint64_t fallback_jit;
    uint64_t invalidated_before_exec;
    uint64_t pfn_invalidations;       /* Records removed via O(bucket) PFN invalidation */
    uint64_t pc_invalidations;        /* Records removed via O(1) PC invalidation */
    uint64_t table_flushes;           /* Whole-table flushes clearing all records & flags */
    uint64_t rollback_failed;
    uint64_t evictions;
    uint64_t auth_rejects;
    /* H3 W351 deferred draft-publish & compile-window safety counters. */
    uint64_t draft_staged;
    uint64_t draft_published;
    uint64_t draft_discarded_flush;
    uint64_t draft_rejected_auth;
    uint64_t draft_rejected_promote;
    uint64_t register_while_busy_violations;
    /* First failing cause for TryExec pre-exec auth rejects only. Index 0 is
     * reserved for NONE; the array is appended to preserve prior field offsets. */
    uint64_t preexec_auth_reject[WAFEX_CIR_PREEXEC_AUTH_REJECT_REASON_COUNT];
    /* Separate from the existing exec-stats ABI; success only. */
    uint64_t strict_rebind_successes;
    /* Optional capacity-eviction ghost heat counters. */
    uint64_t ghost_evictions_saved;
    uint64_t ghost_inherit_events;
    uint64_t ghost_hits_inherited;
    uint64_t ghost_slot_replacements;
    uint64_t ghost_clears;
    /* H3 W533: anti-churn admission & restage attribution (appended). */
    uint64_t miss_restages;
    uint64_t anti_churn_bypasses;
    /* H3 W535: same-page/same-epoch CIR->CIR direct chaining hits (appended). */
    uint64_t chain_hits;
    /* H3 W536: 1-slot direct chain hint & cross-page chain hits (appended). */
    uint64_t chain_hint_hits;
    uint64_t chain_cross_page_hits;
    /* H3 W538: once-validated CIR3 fast-path executions (appended). */
    uint64_t preval_hits;
    /* H3 W546: in-chain strict rebind & early-exit attribution (appended). */
    uint64_t chain_rebind_hits;
    uint64_t chain_exit_miss;
    uint64_t chain_exit_promoted;
    uint64_t chain_exit_stale_epoch;
    uint64_t chain_exit_auth_fail;
    uint64_t chain_exit_budget;
    uint64_t chain_exit_max_steps;
    uint64_t chain_exit_other;
    /* H3 W547: promoted & declined-JIT direct handoff telemetry (appended). */
    uint64_t promoted_handoff_hits;
    uint64_t miss_jit_handoff_hits;
    uint64_t miss_cold;
    uint64_t miss_handoff_fallback;
    /* H3 W548: post-JIT direct CIR fast-loop telemetry (appended). */
    uint64_t jit_to_cir_fast_hits;
    uint64_t jit_to_cir_fast_fallback;
};

/* Experimental per-guest-PC committed CIR3 measurement. Kept separate from
 * the long-standing sidecar counters and disabled by WafexCirSidecarInit. */
struct WafexCirExecRangeStats {
    uint32_t enabled;
    uint32_t pad0;
    uint64_t start_pc; /* Inclusive. */
    uint64_t end_pc;   /* Exclusive. */
    uint64_t cir3_blocks;
    uint64_t guest_insns;
    uint64_t vector_alu_blocks;
};

/* H3 W353 bounded handoff trace ring (exact before/after PC/budget/retired). */
#define WAFEX_CIR_TRACE_CAP 64u
enum WafexCirTraceKind {
    WAFEX_CIR_TRACE_DRAFT_REDISPATCH = 1u,
    WAFEX_CIR_TRACE_CIR_EXEC         = 2u,
    WAFEX_CIR_TRACE_PROMOTE_HANDOFF  = 3u,
};
struct WafexCirTraceEvent {
    uint32_t kind;
    uint32_t insns;       /* CIR_EXEC: completed_insns; PROMOTE: 1 if cold bypassed, 0 else */
    uint64_t expected_pc; /* CIR_EXEC: next_rip; else before_pc */
    uint64_t before_pc;
    uint64_t after_pc;
    uint64_t before_budget;
    uint64_t after_budget;
    uint64_t before_retired;
    uint64_t after_retired;
};

/* A ghost keeps only a heat hint. It never stores executable bytes or CIR. */
struct WafexCirGhostHeat {
    uint32_t valid;
    uint32_t hits;
    uint32_t guest_len;
    uint32_t pad0;
    uint64_t asid;
    uint64_t pc;
    uint64_t snapshot_digest;
};

struct WafexCirSidecar {
    uint32_t enabled;
    uint32_t promote_threshold;
    uint32_t clock;
    uint32_t pending_promote_valid;
    uint64_t pending_promote_asid;
    uint64_t pending_promote_pc;
    uint32_t force_jit_retry_valid;
    uint32_t pad0;
    uint64_t force_jit_retry_asid;
    uint64_t force_jit_retry_pc;
    uint64_t last_live_asid;
    uint32_t compile_window_open;
    uint32_t jit_busy;
    uint32_t cir_draft_valid;
    uint32_t cir_draft_guest_len;
    uint32_t cir_draft_len;
    uint32_t compile_bypass_cold;
    uint64_t cir_draft_pc;
    uint32_t cir_draft_slot; /* WAFEX_CIR_SIDECAR_SLOT_NONE or unpublished free slot */
    uint32_t cir_draft_pad0;
    uint8_t cir_draft_buf[WAFEX_CIR_SIDECAR_BLOB_MAX];
    uint32_t hash_used;
    uint32_t free_top;
    struct WafexCirPageAuthOps auth;
    /* Power-of-2 open-addressed hash table (load <= 0.5, backward-shift delete: zero tombstones). */
    uint32_t pc_hash[WAFEX_CIR_SIDECAR_HASH_CAP];
    /* Power-of-2 intrusive PFN bucket heads for O(bucket) PFN-filtered invalidation. */
    uint32_t pfn0_heads[WAFEX_CIR_SIDECAR_PFN_HASH_CAP];
    uint32_t pfn1_heads[WAFEX_CIR_SIDECAR_PFN_HASH_CAP];
    /* O(1) free-slot stack. */
    uint32_t free_slots[WAFEX_CIR_SIDECAR_CAP];
    struct WafexCirSidecarRecord records[WAFEX_CIR_SIDECAR_CAP];
    struct WafexCirSidecarStats stats;
    uint32_t trace_head;
    uint32_t trace_count;
    struct WafexCirTraceEvent trace[WAFEX_CIR_TRACE_CAP];
    /* Default-off and appended so existing member offsets remain stable. */
    uint32_t strict_rebind_enabled;
    /* Small per-sidecar FIFO ghost table, default-off and heat-only. */
    uint32_t ghost_enabled;
    uint32_t ghost_count;
    uint8_t ghost_way_next[WAFEX_CIR_GHOST_SET_COUNT];
    struct WafexCirGhostHeat ghost_heat[WAFEX_CIR_GHOST_CAP];
    /* Appended experimental telemetry; existing member offsets stay stable. */
    struct WafexCirExecRangeStats exec_range_stats;
    /* H3 W533: default-off per-(asid, pc) capacity-eviction anti-churn filter. */
    uint32_t anti_churn_enabled;
    /* H3 W535/W536/W537/W540: default-off CIR->CIR direct chain mode
     * (0=off, 1=same-page/32, 2=cross-page/auth16/hint1/256, 3=+deferred run sync+2-way hint). */
    uint32_t chain_enabled;
    /* H3 W538: default-off lazy once-per-record CIR3 static validation. */
    uint32_t preval_enabled;
    uint64_t churn_seen[WAFEX_CIR_CHURN_CAP];
    /* H3 W536/W540: speculative 2-way chain target hints (stored as slot + 1, 0 = empty). */
    uint32_t chain_hint[WAFEX_CIR_SIDECAR_CAP];
    uint32_t chain_hint2[WAFEX_CIR_SIDECAR_CAP];
    /* H3 W547: epoch-stamped direct-mapped ready-JIT handoff hints (.bss, 0 B stack). */
    struct WafexCirJitHint jit_hints[WAFEX_CIR_JIT_HINT_CAP];
    /* H3 W550: L1-resident direct-mapped CIR entry slot hint + MRU tail eviction hand. */
    uint32_t entry_hint[WAFEX_CIR_JIT_HINT_CAP];
    uint32_t mru_hand;
};

static inline uint32_t wafex_cir_jit_hint_idx_early(uint64_t pc) {
    return (uint32_t)((pc * UINT64_C(0x9e3779b97f4a7c15)) >> 54u) &
           WAFEX_CIR_JIT_HINT_MASK;
}

static inline void wafex_cir_record_trace(struct WafexCirSidecar *sc,
                                          uint32_t kind,
                                          uint32_t insns,
                                          uint64_t expected_pc,
                                          uint64_t before_pc,
                                          uint64_t after_pc,
                                          uint64_t before_budget,
                                          uint64_t after_budget,
                                          uint64_t before_retired,
                                          uint64_t after_retired) {
    if (!sc) return;
    const uint32_t idx = sc->trace_head & (WAFEX_CIR_TRACE_CAP - 1u);
    struct WafexCirTraceEvent *ev = &sc->trace[idx];
    ev->kind = kind;
    ev->insns = insns;
    ev->expected_pc = expected_pc;
    ev->before_pc = before_pc;
    ev->after_pc = after_pc;
    ev->before_budget = before_budget;
    ev->after_budget = after_budget;
    ev->before_retired = before_retired;
    ev->after_retired = after_retired;
    sc->trace_head = (sc->trace_head + 1u) & (WAFEX_CIR_TRACE_CAP - 1u);
    if (sc->trace_count < WAFEX_CIR_TRACE_CAP) ++sc->trace_count;
}

static inline uint16_t wafex_cir_rd16(const uint8_t *p) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    uint16_t v;
    __builtin_memcpy(&v, p, 2u);
    return v;
#else
    return (uint16_t)(((uint16_t)p[0]) | ((uint16_t)p[1] << 8));
#endif
}
static inline uint32_t wafex_cir_rd32(const uint8_t *p) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    uint32_t v;
    __builtin_memcpy(&v, p, 4u);
    return v;
#else
    return ((uint32_t)p[0]) | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
#endif
}
static inline uint64_t wafex_cir_rd64(const uint8_t *p) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    uint64_t v;
    __builtin_memcpy(&v, p, 8u);
    return v;
#else
    return ((uint64_t)p[0]) | ((uint64_t)p[1] << 8) |
           ((uint64_t)p[2] << 16) | ((uint64_t)p[3] << 24) |
           ((uint64_t)p[4] << 32) | ((uint64_t)p[5] << 40) |
           ((uint64_t)p[6] << 48) | ((uint64_t)p[7] << 56);
#endif
}
static inline void wafex_cir_wr32(uint8_t *p, uint32_t v) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    __builtin_memcpy(p, &v, 4u);
#else
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
#endif
}
static inline void wafex_cir_wr64(uint8_t *p, uint64_t v) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    __builtin_memcpy(p, &v, 8u);
#else
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
    p[4] = (uint8_t)((v >> 32) & 0xffu);
    p[5] = (uint8_t)((v >> 40) & 0xffu);
    p[6] = (uint8_t)((v >> 48) & 0xffu);
    p[7] = (uint8_t)((v >> 56) & 0xffu);
#endif
}

static inline uint32_t wafex_cir_pop8(uint8_t x) {
    return (uint32_t)__builtin_popcount((unsigned)x);
}

static inline uint64_t wafex_cir_mix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

static inline uint64_t wafex_cir_guest_snapshot_digest(const uint8_t *bytes,
                                                        uint32_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (uint32_t i = 0u; i < len; ++i) {
        h = (h ^ (uint64_t)bytes[i]) * 1099511628211ULL;
    }
    return wafex_cir_mix64(h ^ ((uint64_t)len << 32));
}

static inline void wafex_cir_ghost_clear(struct WafexCirSidecar *sc) {
    if (!sc) return;
    if (sc->ghost_count != 0u) ++sc->stats.ghost_clears;
    __builtin_memset(sc->ghost_heat, 0, sizeof(sc->ghost_heat));
    __builtin_memset(sc->ghost_way_next, 0, sizeof(sc->ghost_way_next));
    sc->ghost_count = 0u;
}

static inline int wafex_cir_ghost_key_matches(
    const struct WafexCirGhostHeat *g, uint64_t asid, uint64_t pc,
    uint32_t guest_len, uint64_t digest) {
    return g->valid && g->asid == asid && g->pc == pc &&
           g->guest_len == guest_len && g->snapshot_digest == digest;
}

static inline uint32_t wafex_cir_ghost_set(
    uint64_t asid, uint64_t pc, uint32_t guest_len, uint64_t digest) {
    const uint64_t key = asid ^ wafex_cir_mix64(pc) ^ digest ^
                         ((uint64_t)guest_len << 32);
    return (uint32_t)(wafex_cir_mix64(key) & WAFEX_CIR_GHOST_SET_MASK);
}

static inline void wafex_cir_ghost_remember(
    struct WafexCirSidecar *sc, const struct WafexCirSidecarRecord *r) {
    if (!sc || !sc->ghost_enabled || !r || !r->valid || r->promoted ||
        r->source_kind != WAFEX_CIR_SRC_REAL_FEX_IR ||
        r->format != WAFEX_CIR_FMT_CIR3 || !r->has_guest_bytes ||
        r->guest_len == 0u || r->guest_len > WAFEX_CIR_SIDECAR_GUEST_MAX ||
        r->pfn0 == 0ULL || r->blob_len < WAFEX_CIR_SIDECAR_MIN_BLOB ||
        r->blob_len > WAFEX_CIR_SIDECAR_BLOB_MAX ||
        r->blob[0] != 'C' || r->blob[1] != 'I' ||
        r->blob[2] != 'R' || r->blob[3] != '3' ||
        wafex_cir_rd32(r->blob + 4u) != r->blob_len ||
        wafex_cir_rd64(r->blob + 8u) != r->pc ||
        r->guest_insns == 0u || r->guest_insns > 64u || r->hits == 0u) {
        return;
    }
    const uint64_t digest = wafex_cir_guest_snapshot_digest(r->guest_bytes,
                                                            r->guest_len);
    const uint32_t set = wafex_cir_ghost_set(r->asid, r->pc, r->guest_len, digest);
    const uint32_t first = set * WAFEX_CIR_GHOST_WAYS;
    uint32_t empty = WAFEX_CIR_SIDECAR_SLOT_NONE;
    for (uint32_t way = 0u; way < WAFEX_CIR_GHOST_WAYS; ++way) {
        const uint32_t i = first + way;
        struct WafexCirGhostHeat *g = &sc->ghost_heat[i];
        if (wafex_cir_ghost_key_matches(g, r->asid, r->pc, r->guest_len, digest)) {
            if (r->hits > g->hits) g->hits = r->hits;
            ++sc->stats.ghost_evictions_saved;
            return;
        }
        if (!g->valid && empty == WAFEX_CIR_SIDECAR_SLOT_NONE) empty = i;
    }
    uint32_t slot = empty;
    if (slot == WAFEX_CIR_SIDECAR_SLOT_NONE) {
        const uint32_t way = sc->ghost_way_next[set] & (WAFEX_CIR_GHOST_WAYS - 1u);
        sc->ghost_way_next[set] = (uint8_t)((way + 1u) & (WAFEX_CIR_GHOST_WAYS - 1u));
        slot = first + way;
        ++sc->stats.ghost_slot_replacements;
    } else {
        ++sc->ghost_count;
    }
    struct WafexCirGhostHeat *g = &sc->ghost_heat[slot];
    g->valid = 1u;
    g->hits = r->hits;
    g->guest_len = r->guest_len;
    g->pad0 = 0u;
    g->asid = r->asid;
    g->pc = r->pc;
    g->snapshot_digest = digest;
    ++sc->stats.ghost_evictions_saved;
}

static inline uint32_t wafex_cir_ghost_take(
    struct WafexCirSidecar *sc, uint64_t asid, uint64_t pc,
    const uint8_t *guest_bytes, uint32_t guest_len) {
    if (!sc || !sc->ghost_enabled || !guest_bytes || guest_len == 0u ||
        guest_len > WAFEX_CIR_SIDECAR_GUEST_MAX) {
        return 0u;
    }
    const uint64_t digest = wafex_cir_guest_snapshot_digest(guest_bytes, guest_len);
    const uint32_t first = wafex_cir_ghost_set(asid, pc, guest_len, digest) *
                           WAFEX_CIR_GHOST_WAYS;
    for (uint32_t way = 0u; way < WAFEX_CIR_GHOST_WAYS; ++way) {
        const uint32_t i = first + way;
        struct WafexCirGhostHeat *g = &sc->ghost_heat[i];
        if (!wafex_cir_ghost_key_matches(g, asid, pc, guest_len, digest)) continue;
        const uint32_t hits = g->hits;
        __builtin_memset(g, 0, sizeof(*g));
        if (sc->ghost_count) --sc->ghost_count;
        ++sc->stats.ghost_inherit_events;
        sc->stats.ghost_hits_inherited += hits;
        return hits;
    }
    return 0u;
}

static inline uint32_t wafex_cir_pc_bucket(uint64_t asid, uint64_t pc) {
    return (uint32_t)(wafex_cir_mix64(asid ^ wafex_cir_mix64(pc)) & WAFEX_CIR_SIDECAR_HASH_MASK);
}

static inline uint32_t wafex_cir_pfn_bucket(uint64_t pfn) {
    return (uint32_t)(wafex_cir_mix64(pfn) & WAFEX_CIR_SIDECAR_PFN_HASH_MASK);
}

static inline void wafex_cir_reset_indices(struct WafexCirSidecar *sc) {
    for (uint32_t i = 0u; i < WAFEX_CIR_SIDECAR_HASH_CAP; ++i) {
        sc->pc_hash[i] = WAFEX_CIR_SIDECAR_SLOT_NONE;
    }
    for (uint32_t i = 0u; i < WAFEX_CIR_SIDECAR_PFN_HASH_CAP; ++i) {
        sc->pfn0_heads[i] = WAFEX_CIR_SIDECAR_SLOT_NONE;
        sc->pfn1_heads[i] = WAFEX_CIR_SIDECAR_SLOT_NONE;
    }
    for (uint32_t i = 0u; i < WAFEX_CIR_SIDECAR_CAP; ++i) {
        sc->free_slots[i] = (WAFEX_CIR_SIDECAR_CAP - 1u) - i;
        sc->records[i].pfn0_prev = WAFEX_CIR_SIDECAR_SLOT_NONE;
        sc->records[i].pfn0_next = WAFEX_CIR_SIDECAR_SLOT_NONE;
        sc->records[i].pfn1_prev = WAFEX_CIR_SIDECAR_SLOT_NONE;
        sc->records[i].pfn1_next = WAFEX_CIR_SIDECAR_SLOT_NONE;
        sc->records[i].clock_ref = 0u;
        sc->chain_hint[i] = 0u;
        sc->chain_hint2[i] = 0u;
    }
    sc->hash_used = 0u;
    sc->free_top = WAFEX_CIR_SIDECAR_CAP;
    sc->clock = 0u;
    sc->cir_draft_slot = WAFEX_CIR_SIDECAR_SLOT_NONE;
}

static inline void wafex_cir_clear_transient_flags(struct WafexCirSidecar *sc,
                                                   uint64_t asid,
                                                   uint64_t pc) {
    if (sc->pending_promote_valid && sc->pending_promote_pc == pc &&
        (sc->pending_promote_asid == 0ULL || sc->pending_promote_asid == asid)) {
        sc->pending_promote_valid = 0u;
        sc->pending_promote_asid = 0ULL;
        sc->pending_promote_pc = 0ULL;
    }
    if (sc->force_jit_retry_valid && sc->force_jit_retry_pc == pc &&
        (sc->force_jit_retry_asid == 0ULL || sc->force_jit_retry_asid == asid)) {
        sc->force_jit_retry_valid = 0u;
        sc->force_jit_retry_asid = 0ULL;
        sc->force_jit_retry_pc = 0ULL;
    }
}

static inline uint32_t wafex_cir_pc_hash_find(const struct WafexCirSidecar *sc,
                                              uint64_t asid,
                                              uint64_t pc) {
    uint32_t pos = wafex_cir_pc_bucket(asid, pc);
    for (uint32_t step = 0u; step < WAFEX_CIR_SIDECAR_HASH_CAP; ++step) {
        const uint32_t slot = sc->pc_hash[pos];
        if (slot == WAFEX_CIR_SIDECAR_SLOT_NONE) {
            return WAFEX_CIR_SIDECAR_SLOT_NONE;
        }
        const struct WafexCirSidecarRecord *r = &sc->records[slot];
        if (r->valid && r->asid == asid && r->pc == pc) {
            return slot;
        }
        pos = (pos + 1u) & WAFEX_CIR_SIDECAR_HASH_MASK;
    }
    return WAFEX_CIR_SIDECAR_SLOT_NONE;
}

static inline void wafex_cir_pc_hash_insert(struct WafexCirSidecar *sc, uint32_t slot) {
    const struct WafexCirSidecarRecord *r = &sc->records[slot];
    uint32_t pos = wafex_cir_pc_bucket(r->asid, r->pc);
    for (uint32_t step = 0u; step < WAFEX_CIR_SIDECAR_HASH_CAP; ++step) {
        if (sc->pc_hash[pos] == WAFEX_CIR_SIDECAR_SLOT_NONE) {
            sc->pc_hash[pos] = slot;
            ++sc->hash_used;
            return;
        }
        pos = (pos + 1u) & WAFEX_CIR_SIDECAR_HASH_MASK;
    }
}

/* Zero-tombstone backward-shift deletion (Knuth TAOCP 6.4 Alg R).
 * Keeps all probe chains exact and bounded under unlimited churn. */
static inline void wafex_cir_pc_hash_remove_slot(struct WafexCirSidecar *sc,
                                                 uint32_t target_slot,
                                                 uint64_t asid,
                                                 uint64_t pc) {
    uint32_t pos = wafex_cir_pc_bucket(asid, pc);
    uint32_t found = WAFEX_CIR_SIDECAR_SLOT_NONE;
    for (uint32_t step = 0u; step < WAFEX_CIR_SIDECAR_HASH_CAP; ++step) {
        const uint32_t s = sc->pc_hash[pos];
        if (s == WAFEX_CIR_SIDECAR_SLOT_NONE) return;
        if (s == target_slot) { found = pos; break; }
        pos = (pos + 1u) & WAFEX_CIR_SIDECAR_HASH_MASK;
    }
    if (found == WAFEX_CIR_SIDECAR_SLOT_NONE) return;
    if (sc->hash_used > 0u) --sc->hash_used;

    uint32_t hole = found;
    uint32_t cur = (hole + 1u) & WAFEX_CIR_SIDECAR_HASH_MASK;
    for (uint32_t step = 0u; step < WAFEX_CIR_SIDECAR_HASH_CAP; ++step) {
        const uint32_t s = sc->pc_hash[cur];
        if (s == WAFEX_CIR_SIDECAR_SLOT_NONE) {
            sc->pc_hash[hole] = WAFEX_CIR_SIDECAR_SLOT_NONE;
            return;
        }
        const struct WafexCirSidecarRecord *r = &sc->records[s];
        const uint32_t home = wafex_cir_pc_bucket(r->asid, r->pc);
        const uint32_t dist_home = (cur - home) & WAFEX_CIR_SIDECAR_HASH_MASK;
        const uint32_t dist_hole = (cur - hole) & WAFEX_CIR_SIDECAR_HASH_MASK;
        if (dist_home >= dist_hole) {
            sc->pc_hash[hole] = s;
            hole = cur;
        }
        cur = (cur + 1u) & WAFEX_CIR_SIDECAR_HASH_MASK;
    }
    sc->pc_hash[hole] = WAFEX_CIR_SIDECAR_SLOT_NONE;
}

static inline void wafex_cir_pfn_link(struct WafexCirSidecar *sc, uint32_t slot) {
    struct WafexCirSidecarRecord *r = &sc->records[slot];
    const uint32_t b0 = wafex_cir_pfn_bucket(r->pfn0);
    const uint32_t h0 = sc->pfn0_heads[b0];
    r->pfn0_prev = WAFEX_CIR_SIDECAR_SLOT_NONE;
    r->pfn0_next = h0;
    if (h0 != WAFEX_CIR_SIDECAR_SLOT_NONE) sc->records[h0].pfn0_prev = slot;
    sc->pfn0_heads[b0] = slot;

    if (r->has_pfn1) {
        const uint32_t b1 = wafex_cir_pfn_bucket(r->pfn1);
        const uint32_t h1 = sc->pfn1_heads[b1];
        r->pfn1_prev = WAFEX_CIR_SIDECAR_SLOT_NONE;
        r->pfn1_next = h1;
        if (h1 != WAFEX_CIR_SIDECAR_SLOT_NONE) sc->records[h1].pfn1_prev = slot;
        sc->pfn1_heads[b1] = slot;
    } else {
        r->pfn1_prev = WAFEX_CIR_SIDECAR_SLOT_NONE;
        r->pfn1_next = WAFEX_CIR_SIDECAR_SLOT_NONE;
    }
}

static inline void wafex_cir_pfn_unlink(struct WafexCirSidecar *sc, uint32_t slot) {
    struct WafexCirSidecarRecord *r = &sc->records[slot];
    const uint32_t b0 = wafex_cir_pfn_bucket(r->pfn0);
    if (r->pfn0_prev != WAFEX_CIR_SIDECAR_SLOT_NONE) {
        sc->records[r->pfn0_prev].pfn0_next = r->pfn0_next;
    } else if (sc->pfn0_heads[b0] == slot) {
        sc->pfn0_heads[b0] = r->pfn0_next;
    }
    if (r->pfn0_next != WAFEX_CIR_SIDECAR_SLOT_NONE) {
        sc->records[r->pfn0_next].pfn0_prev = r->pfn0_prev;
    }
    r->pfn0_prev = WAFEX_CIR_SIDECAR_SLOT_NONE;
    r->pfn0_next = WAFEX_CIR_SIDECAR_SLOT_NONE;

    if (r->has_pfn1) {
        const uint32_t b1 = wafex_cir_pfn_bucket(r->pfn1);
        if (r->pfn1_prev != WAFEX_CIR_SIDECAR_SLOT_NONE) {
            sc->records[r->pfn1_prev].pfn1_next = r->pfn1_next;
        } else if (sc->pfn1_heads[b1] == slot) {
            sc->pfn1_heads[b1] = r->pfn1_next;
        }
        if (r->pfn1_next != WAFEX_CIR_SIDECAR_SLOT_NONE) {
            sc->records[r->pfn1_next].pfn1_prev = r->pfn1_prev;
        }
        r->pfn1_prev = WAFEX_CIR_SIDECAR_SLOT_NONE;
        r->pfn1_next = WAFEX_CIR_SIDECAR_SLOT_NONE;
    }
}

/* Removes a live slot from pc_hash and both PFN lists, clears all promotion/retry
 * state, and optionally returns the slot to the O(1) free-slot stack. */
static inline void wafex_cir_detach_slot(struct WafexCirSidecar *sc,
                                         uint32_t slot,
                                         int return_to_free) {
    struct WafexCirSidecarRecord *r = &sc->records[slot];
    if (!r->valid) return;
    const uint64_t old_asid = r->asid;
    const uint64_t old_pc = r->pc;
    wafex_cir_pfn_unlink(sc, slot);
    wafex_cir_pc_hash_remove_slot(sc, slot, old_asid, old_pc);
    wafex_cir_clear_transient_flags(sc, old_asid, old_pc);
    r->valid = 0u;
    r->promoted = 0u;
    r->has_guest_bytes = 0u;
    r->has_pfn1 = 0u;
    r->clock_ref = 0u;
    r->pad0 = 0u;
    sc->chain_hint[slot] = 0u;
    sc->chain_hint2[slot] = 0u;
    {
        const uint32_t eh_idx = wafex_cir_jit_hint_idx_early(old_pc);
        if (sc->entry_hint[eh_idx] == slot + 1u) {
            sc->entry_hint[eh_idx] = 0u;
        }
    }
    r->hits = 0u;
    r->guest_len = 0u;
    r->blob_len = 0u;
    r->guest_insns = 0u;
    r->pc = 0ULL;
    r->asid = 0ULL;
    r->code_gen = 0ULL;
    r->link_epoch = 0ULL;
    r->coarse_code_gen = 0ULL;
    r->pfn0 = 0ULL;
    r->pfn1 = 0ULL;
    if (return_to_free && sc->free_top < WAFEX_CIR_SIDECAR_CAP) {
        sc->free_slots[sc->free_top++] = slot;
    }
}

static inline void WafexCirSidecarFlush(struct WafexCirSidecar *sc) {
    if (!sc) return;
    for (uint32_t i = 0u; i < WAFEX_CIR_SIDECAR_CAP; ++i) {
        sc->records[i].valid = 0u;
        sc->records[i].promoted = 0u;
        sc->records[i].has_guest_bytes = 0u;
        sc->records[i].has_pfn1 = 0u;
        sc->records[i].clock_ref = 0u;
        sc->records[i].hits = 0u;
        sc->records[i].pc = 0ULL;
        sc->records[i].asid = 0ULL;
        sc->records[i].code_gen = 0ULL;
        sc->records[i].link_epoch = 0ULL;
        sc->records[i].coarse_code_gen = 0ULL;
        sc->records[i].pfn0 = 0ULL;
        sc->records[i].pfn1 = 0ULL;
    }
    sc->pending_promote_valid = 0u;
    sc->pending_promote_asid = 0ULL;
    sc->pending_promote_pc = 0ULL;
    sc->force_jit_retry_valid = 0u;
    sc->force_jit_retry_asid = 0ULL;
    sc->force_jit_retry_pc = 0ULL;
    sc->last_live_asid = 0ULL;
    sc->cir_draft_valid = 0u;
    sc->cir_draft_guest_len = 0u;
    sc->cir_draft_len = 0u;
    sc->cir_draft_pc = 0ULL;
    sc->cir_draft_slot = WAFEX_CIR_SIDECAR_SLOT_NONE;
    wafex_cir_reset_indices(sc);
    if (sc->ghost_enabled) wafex_cir_ghost_clear(sc);
    __builtin_memset(sc->churn_seen, 0, sizeof(sc->churn_seen));
    __builtin_memset(sc->jit_hints, 0, sizeof(sc->jit_hints));
    __builtin_memset(sc->entry_hint, 0, sizeof(sc->entry_hint));
    sc->mru_hand = 0u;
    ++sc->stats.table_flushes;
}

static inline uint32_t WafexCirSidecarInvalidatePc(struct WafexCirSidecar *sc,
                                                   uint64_t asid,
                                                   uint64_t pc) {
    if (!sc) return 0u;
    wafex_cir_clear_transient_flags(sc, asid, pc);
    const uint32_t slot = wafex_cir_pc_hash_find(sc, asid, pc);
    if (slot == WAFEX_CIR_SIDECAR_SLOT_NONE) return 0u;
    wafex_cir_detach_slot(sc, slot, 1);
    ++sc->stats.pc_invalidations;
    return 1u;
}

/* O(bucket) PFN-filtered invalidation covering both primary pfn0 and cross-page pfn1. */
static inline uint32_t WafexCirSidecarInvalidatePfn(struct WafexCirSidecar *sc,
                                                    uint64_t pfn) {
    if (!sc || pfn == 0ULL || pfn == 0xffffffffffffffffULL) return 0u;
    const uint32_t b = wafex_cir_pfn_bucket(pfn);
    uint32_t removed = 0u;

    uint32_t cur = sc->pfn0_heads[b];
    while (cur != WAFEX_CIR_SIDECAR_SLOT_NONE) {
        const uint32_t next = sc->records[cur].pfn0_next;
        if (sc->records[cur].valid && sc->records[cur].pfn0 == pfn) {
            wafex_cir_detach_slot(sc, cur, 1);
            ++removed;
        }
        cur = next;
    }

    cur = sc->pfn1_heads[b];
    while (cur != WAFEX_CIR_SIDECAR_SLOT_NONE) {
        const uint32_t next = sc->records[cur].pfn1_next;
        if (sc->records[cur].valid && sc->records[cur].has_pfn1 &&
            sc->records[cur].pfn1 == pfn) {
            wafex_cir_detach_slot(sc, cur, 1);
            ++removed;
        }
        cur = next;
    }

    sc->stats.pfn_invalidations += removed;
    return removed;
}

static inline void WafexCirSidecarInit(struct WafexCirSidecar *sc,
                                       const struct WafexCirPageAuthOps *auth,
                                       uint32_t enabled,
                                       uint32_t promote_threshold) {
    __builtin_memset(sc, 0, sizeof(*sc));
    wafex_cir_reset_indices(sc);
    if (auth) sc->auth = *auth;
    sc->promote_threshold = promote_threshold > 0u ? promote_threshold : 32u;
    sc->enabled = (enabled && auth && auth->sync_and_get_epoch &&
                   auth->authorize_exec_block) ? 1u : 0u;
}

/* Experimental only: enable before any record is published, so every eligible
 * real CIR3 record receives a stable coarse-generation stamp at creation. */
static inline int WafexCirSidecarSetStrictRebindEnabled(
    struct WafexCirSidecar *sc, uint32_t enabled) {
    if (!sc) return 0;
    if (!enabled) {
        sc->strict_rebind_enabled = 0u;
        return 1;
    }
    if (!sc->auth.sync_and_get_epoch || !sc->auth.authorize_exec_block ||
        !sc->auth.get_coarse_code_gen || !sc->auth.strict_rebind_allowed ||
        sc->hash_used != 0u || sc->cir_draft_valid || sc->compile_window_open ||
        sc->jit_busy) {
        sc->strict_rebind_enabled = 0u;
        return 0;
    }
    sc->strict_rebind_enabled = 1u;
    return 1;
}

static inline uint64_t wafex_cir_churn_tag(uint64_t asid, uint64_t pc) {
    uint64_t h = asid * 0x9e3779b97f4a7c15ULL ^ (pc + 0x517cc1b727220a95ULL);
    h ^= h >> 30;
    h *= 0xbf58476d1ce4e5b9ULL;
    h ^= h >> 27;
    h *= 0x94d049bb133111ebULL;
    h ^= h >> 31;
    return h ? h : 1ULL;
}

static inline uint32_t wafex_cir_churn_idx(uint64_t tag) {
    return (uint32_t)(tag & (uint64_t)WAFEX_CIR_CHURN_MASK);
}

static inline void wafex_cir_churn_mark_evicted(
    struct WafexCirSidecar *sc, uint64_t asid, uint64_t pc) {
    if (!sc || asid == 0ULL) return;
    const uint64_t tag = wafex_cir_churn_tag(asid, pc);
    sc->churn_seen[wafex_cir_churn_idx(tag)] = tag;
}

static inline int wafex_cir_churn_is_evicted(
    const struct WafexCirSidecar *sc, uint64_t asid, uint64_t pc) {
    if (!sc || asid == 0ULL) return 0;
    const uint64_t tag = wafex_cir_churn_tag(asid, pc);
    return sc->churn_seen[wafex_cir_churn_idx(tag)] == tag;
}

/* H3 W533: default-off anti-churn admission switch. When enabled, a (asid, pc)
 * previously capacity-evicted from the bounded sidecar routes directly to
 * linked multiblock JIT instead of restaging CIR endlessly. */
static inline int WafexCirSidecarSetAntiChurnEnabled(
    struct WafexCirSidecar *sc, uint32_t enabled) {
    if (!sc || enabled > 1u || sc->compile_window_open || sc->jit_busy) return 0;
    sc->anti_churn_enabled = enabled;
    return 1;
}

static inline int WafexCirSidecarSetChainEnabled(
    struct WafexCirSidecar *sc, uint32_t enabled) {
    if (!sc || enabled > 1u || sc->compile_window_open || sc->jit_busy) return 0;
    sc->chain_enabled = enabled;
    return 1;
}

static inline int WafexCirSidecarSetChainMode(
    struct WafexCirSidecar *sc, uint32_t mode) {
    if (!sc || mode > 3u || sc->compile_window_open || sc->jit_busy) return 0;
    sc->chain_enabled = mode;
    return 1;
}

static inline int WafexCirSidecarSetPrevalEnabled(
    struct WafexCirSidecar *sc, uint32_t enabled) {
    if (!sc || enabled > 1u || sc->compile_window_open || sc->jit_busy) return 0;
    sc->preval_enabled = enabled;
    return 1;
}

/* Independent heat-only experiment switch. Disabling forgets all ghosts. */
static inline int WafexCirSidecarSetGhostEnabled(
    struct WafexCirSidecar *sc, uint32_t enabled) {
    if (!sc || enabled > 1u || sc->compile_window_open || sc->jit_busy) return 0;
    if (sc->ghost_enabled == enabled) return 1;
    sc->ghost_enabled = enabled;
    if (!enabled) wafex_cir_ghost_clear(sc);
    return 1;
}

/* Opt-in measurement is independently range-scoped; each setter call clears
 * its counts. Changing it during the sensitive JIT window is refused. */
static inline int WafexCirSidecarSetExecRangeStats(
    struct WafexCirSidecar *sc, uint32_t enabled,
    uint64_t start_pc, uint64_t end_pc) {
    if (!sc || enabled > 1u || (enabled && start_pc >= end_pc) ||
        sc->compile_window_open || sc->jit_busy) {
        return 0;
    }
    sc->exec_range_stats.enabled = enabled;
    sc->exec_range_stats.pad0 = 0u;
    sc->exec_range_stats.start_pc = start_pc;
    sc->exec_range_stats.end_pc = end_pc;
    sc->exec_range_stats.cir3_blocks = 0ULL;
    sc->exec_range_stats.guest_insns = 0ULL;
    sc->exec_range_stats.vector_alu_blocks = 0ULL;
    return 1;
}

/* Registers a CIR3 record ONLY after verifying CIR3 header, live kwfex page
 * authorization (non-zero pfn0/pfn1, RX !W), and ALL guest_len live bytes.
 * Explicitly tags provenance (WAFEX_CIR_SRC_REAL_FEX_IR vs WAFEX_CIR_SRC_FIXTURE)
 * so transport fixtures can NEVER inflate real_fex_cir_exports. */
static inline void WafexCirSidecarDiscardDraft(struct WafexCirSidecar *sc);

/* Bounded second-chance clock eviction: scans at most 2 * CAP slots so hot
 * (recently hit or promoted) entries survive cold-block bursts.
 * H3 W550: in chain_mode>=3 on large caches (CAP>=4096), protects the first
 * 31/32 of slots from cyclic 1.05x-cap domino eviction (e.g., py_r1 -> py_r2)
 * by running second-chance CLOCK inside the tail 1/32 window first. */
static inline uint32_t wafex_cir_pick_victim_slot(struct WafexCirSidecar *sc) {
    if (sc->chain_enabled >= 3u && WAFEX_CIR_SIDECAR_CAP >= 4096u) {
        const uint32_t win = WAFEX_CIR_SIDECAR_CAP >> 5u; /* 1024 for CAP=32768 */
        const uint32_t base = WAFEX_CIR_SIDECAR_CAP - win;
        for (uint32_t probe = 0u; probe < win * 2u; ++probe) {
            const uint32_t idx = base + (sc->mru_hand & (win - 1u));
            sc->mru_hand = (sc->mru_hand + 1u) & (win - 1u);
            struct WafexCirSidecarRecord *r = &sc->records[idx];
            if (!r->valid) return idx;
            if (r->promoted || r->hits > 1u || r->clock_ref) {
                r->clock_ref = 0u;
                continue;
            }
            return idx;
        }
    }
    uint32_t victim = sc->clock & (WAFEX_CIR_SIDECAR_CAP - 1u);
    for (uint32_t probe = 0u; probe < (WAFEX_CIR_SIDECAR_CAP * 2u); ++probe) {
        const uint32_t idx = sc->clock & (WAFEX_CIR_SIDECAR_CAP - 1u);
        sc->clock = (sc->clock + 1u) & (WAFEX_CIR_SIDECAR_CAP - 1u);
        struct WafexCirSidecarRecord *r = &sc->records[idx];
        if (!r->valid) {
            victim = idx;
            break;
        }
        if (r->clock_ref) {
            r->clock_ref = 0u;
            continue;
        }
        victim = idx;
        break;
    }
    return victim;
}

static inline int wafex_cir_register_cir3_internal(
    struct WafexCirSidecar *sc,
    uint64_t pc,
    const uint8_t *guest_bytes,
    uint32_t guest_len,
    const uint8_t *cir3_bytes,
    uint32_t cir3_len,
    uint8_t source_kind,
    uint32_t preferred_slot) {
    if (!sc || !sc->enabled || !sc->auth.sync_and_get_epoch ||
        !sc->auth.authorize_exec_block) {
        return 0;
    }
    /* Hard Codex 17:13 CST guard: NEVER publish while compile window open or JIT busy. */
    if (sc->compile_window_open || sc->jit_busy) {
        ++sc->stats.register_while_busy_violations;
        return 0;
    }
    if (!guest_bytes || guest_len == 0u || guest_len > WAFEX_CIR_SIDECAR_GUEST_MAX ||
        !cir3_bytes || cir3_len < WAFEX_CIR_SIDECAR_MIN_BLOB ||
        cir3_len > WAFEX_CIR_SIDECAR_BLOB_MAX) {
        ++sc->stats.auth_rejects;
        return 0;
    }
    if (cir3_bytes[0] != 'C' || cir3_bytes[1] != 'I' ||
        cir3_bytes[2] != 'R' || cir3_bytes[3] != '3') {
        ++sc->stats.auth_rejects;
        return 0;
    }
    if (wafex_cir_rd32(cir3_bytes + 4u) != cir3_len ||
        wafex_cir_rd64(cir3_bytes + 8u) != pc) {
        ++sc->stats.auth_rejects;
        return 0;
    }
    const uint32_t guest_insns = (uint32_t)wafex_cir_rd16(cir3_bytes + 34u);
    if (guest_insns == 0u || guest_insns > 64u) {
        ++sc->stats.auth_rejects;
        return 0;
    }
    uint64_t asid = 0ULL, code_gen = 0ULL, link_epoch = 0ULL;
    if (!sc->auth.sync_and_get_epoch(sc->auth.ctx, &asid, &code_gen, &link_epoch) ||
        asid == 0ULL) {
        ++sc->stats.auth_rejects;
        return 0;
    }
    sc->last_live_asid = asid;
    if ((uint64_t)(guest_len - 1u) > UINT64_MAX - pc) {
        ++sc->stats.auth_rejects;
        return 0;
    }
    const int cross = ((pc & ~0xfffULL) != ((pc + (uint64_t)(guest_len - 1u)) & ~0xfffULL));
    const int strict_stamp = sc->strict_rebind_enabled &&
        source_kind == WAFEX_CIR_SRC_REAL_FEX_IR && !cross;
    uint64_t coarse_code_gen = 0ULL;
    if (strict_stamp &&
        !sc->auth.get_coarse_code_gen(sc->auth.ctx, &coarse_code_gen)) {
        ++sc->stats.auth_rejects;
        return 0;
    }
    uint64_t pfn0 = 0ULL, pfn1 = 0ULL;
    if (!sc->auth.authorize_exec_block(sc->auth.ctx, pc, guest_len, guest_bytes,
                                       0ULL, 0ULL, &pfn0, &pfn1) ||
        pfn0 == 0ULL) {
        ++sc->stats.auth_rejects;
        return 0;
    }
    if (cross && (pfn1 == 0ULL || pfn1 == 0xffffffffffffffffULL)) {
        ++sc->stats.auth_rejects;
        return 0;
    }
    if (strict_stamp) {
        uint64_t asid_after = 0ULL, gen_after = 0ULL, epoch_after = 0ULL;
        uint64_t coarse_after = 0ULL;
        if (!sc->auth.sync_and_get_epoch(sc->auth.ctx, &asid_after,
                                         &gen_after, &epoch_after) ||
            asid_after != asid || gen_after != code_gen ||
            epoch_after != link_epoch ||
            !sc->auth.get_coarse_code_gen(sc->auth.ctx, &coarse_after) ||
            coarse_after != coarse_code_gen) {
            ++sc->stats.auth_rejects;
            return 0;
        }
    }

    uint32_t slot = wafex_cir_pc_hash_find(sc, asid, pc);
    if (slot != WAFEX_CIR_SIDECAR_SLOT_NONE) {
        /* Replacing an existing (asid, pc) entry: detach old (pfn0, pfn1) links
         * and clear any stale promoted/retry flags cleanly before re-insert. */
        wafex_cir_detach_slot(sc, slot, 0);
    } else if (preferred_slot != WAFEX_CIR_SIDECAR_SLOT_NONE &&
               sc->free_top > 0u &&
               sc->free_slots[sc->free_top - 1u] == preferred_slot &&
               !sc->records[preferred_slot].valid) {
        /* Single-copy deferred publish fast path: blob already resides in records[slot].blob. */
        slot = sc->free_slots[--sc->free_top];
    } else if (sc->free_top > 0u) {
        slot = sc->free_slots[--sc->free_top];
    } else {
        slot = wafex_cir_pick_victim_slot(sc);
        wafex_cir_churn_mark_evicted(sc, sc->records[slot].asid, sc->records[slot].pc);
        wafex_cir_ghost_remember(sc, &sc->records[slot]);
        wafex_cir_detach_slot(sc, slot, 0);
        ++sc->stats.evictions;
    }
    if (wafex_cir_churn_is_evicted(sc, asid, pc)) {
        ++sc->stats.miss_restages;
    }
    if (sc->cir_draft_valid && sc->cir_draft_slot == slot) {
        WafexCirSidecarDiscardDraft(sc);
    }
    wafex_cir_clear_transient_flags(sc, asid, pc);
    const uint32_t inherited_hits = source_kind == WAFEX_CIR_SRC_REAL_FEX_IR
        ? wafex_cir_ghost_take(sc, asid, pc, guest_bytes, guest_len) : 0u;
    struct WafexCirSidecarRecord *r = &sc->records[slot];
    r->valid = 1u;
    r->promoted = 0u;
    r->has_guest_bytes = 1u;
    r->format = WAFEX_CIR_FMT_CIR3;
    r->source_kind = (source_kind == WAFEX_CIR_SRC_REAL_FEX_IR)
                         ? WAFEX_CIR_SRC_REAL_FEX_IR
                         : WAFEX_CIR_SRC_FIXTURE;
    r->has_pfn1 = cross ? 1u : 0u;
    r->clock_ref = 0u;
    r->pad0 = 0u;
    sc->chain_hint[slot] = 0u;
    sc->chain_hint2[slot] = 0u;
    r->hits = inherited_hits;
    r->guest_len = guest_len;
    r->blob_len = cir3_len;
    r->guest_insns = guest_insns;
    r->pc = pc;
    r->asid = asid;
    r->code_gen = code_gen;
    r->link_epoch = link_epoch;
    r->coarse_code_gen = strict_stamp ? coarse_code_gen : 0ULL;
    r->pfn0 = pfn0;
    r->pfn1 = cross ? pfn1 : 0xffffffffffffffffULL;
    __builtin_memcpy(r->guest_bytes, guest_bytes, guest_len);
    if ((const uint8_t *)r->blob != cir3_bytes) {
        __builtin_memcpy(r->blob, cir3_bytes, cir3_len);
    }
    wafex_cir_pc_hash_insert(sc, slot);
    wafex_cir_pfn_link(sc, slot);
    sc->entry_hint[wafex_cir_jit_hint_idx_early(pc)] = slot + 1u;
    ++sc->stats.records_registered;
    if (r->source_kind == WAFEX_CIR_SRC_REAL_FEX_IR) {
        ++sc->stats.real_fex_cir_exports;
    } else {
        ++sc->stats.fixture_cir_exports;
    }
    return 1;
}

static inline int WafexCirSidecarRegisterRecordEx(
    struct WafexCirSidecar *sc,
    uint64_t pc,
    const uint8_t *guest_bytes,
    uint32_t guest_len,
    const uint8_t *cir3_bytes,
    uint32_t cir3_len,
    uint8_t source_kind) {
    return wafex_cir_register_cir3_internal(
        sc, pc, guest_bytes, guest_len, cir3_bytes, cir3_len,
        source_kind, WAFEX_CIR_SIDECAR_SLOT_NONE);
}

/* Back-compat wrapper defaults strictly to WAFEX_CIR_SRC_FIXTURE so callers
 * must explicitly opt into WAFEX_CIR_SRC_REAL_FEX_IR via RegisterRecordEx(). */
static inline int WafexCirSidecarRegisterRecord(
    struct WafexCirSidecar *sc,
    uint64_t pc,
    const uint8_t *guest_bytes,
    uint32_t guest_len,
    const uint8_t *cir3_bytes,
    uint32_t cir3_len) {
    return WafexCirSidecarRegisterRecordEx(
        sc, pc, guest_bytes, guest_len, cir3_bytes, cir3_len,
        WAFEX_CIR_SRC_FIXTURE);
}

/* Validates a CIR4 multi-block header strictly requiring SAFE_PRED (0x01).
 * Rejects legacy CIR4 (hdr_flags == 0) and any malformed length/block/record count. */
static inline int wafex_cir_validate_cir4_header(
    const uint8_t *b,
    uint32_t len,
    uint64_t pc,
    uint8_t *out_num_blocks,
    uint8_t *out_max_steps) {
    if (!b || len < WAFEX_CIR4_HDR_BYTES + WAFEX_CIR4_BLK_BYTES ||
        len > WAFEX_CIR_SIDECAR_BLOB_MAX) {
        return 0;
    }
    if (b[0] != 'C' || b[1] != 'I' || b[2] != 'R' || b[3] != '4') return 0;
    const uint32_t total = wafex_cir_rd32(b + 4u);
    const uint64_t entry = wafex_cir_rd64(b + 8u);
    const uint8_t nb = b[16];
    const uint8_t max_steps = b[17];
    const uint8_t hdr_flags = b[18];
    const uint8_t reserved = b[19];
    const uint32_t nrecs = wafex_cir_rd32(b + 20u);
    if (total != len || entry != pc) return 0;
    if (nb == 0u || nb > (uint32_t)WAFEX_CIR4_MAX_BLOCKS) return 0;
    if (max_steps == 0u || max_steps > (uint32_t)WAFEX_CIR4_MAX_STEPS) return 0;
    if (hdr_flags != (uint8_t)WAFEX_CIR4_HDR_FLAG_SAFE_PRED) return 0; /* Strict parity with ColdIR2BExecute. */
    if (reserved != 0u || nrecs > WAFEX_CIR4_MAX_RECS) return 0;
    const uint64_t expected = (uint64_t)WAFEX_CIR4_HDR_BYTES +
                              (uint64_t)nb * (uint64_t)WAFEX_CIR4_BLK_BYTES +
                              (uint64_t)nrecs * (uint64_t)WAFEX_CIR4_REC_BYTES;
    if (expected != (uint64_t)total) return 0;
    if (out_num_blocks) *out_num_blocks = nb;
    if (out_max_steps) *out_max_steps = max_steps;
    return 1;
}

/* Registers a strictly validated CIR4 multi-block record (separate from CIR3;
 * NEVER aliases CIR4 as CIR3). Requires SAFE_PRED (0x01) + live kwfex RX !W auth. */
static inline int WafexCirSidecarRegisterCir4Ex(
    struct WafexCirSidecar *sc,
    uint64_t pc,
    const uint8_t *guest_bytes,
    uint32_t guest_len,
    const uint8_t *cir4_bytes,
    uint32_t cir4_len,
    uint32_t guest_insns,
    uint8_t source_kind) {
    if (!sc || !sc->enabled || !sc->auth.sync_and_get_epoch ||
        !sc->auth.authorize_exec_block) {
        return 0;
    }
    /* Hard Codex 17:13 CST guard: NEVER publish while compile window open or JIT busy. */
    if (sc->compile_window_open || sc->jit_busy) {
        ++sc->stats.register_while_busy_violations;
        return 0;
    }
    if (!guest_bytes || guest_len == 0u || guest_len > WAFEX_CIR_SIDECAR_GUEST_MAX ||
        guest_insns == 0u || guest_insns > 64u ||
        !wafex_cir_validate_cir4_header(cir4_bytes, cir4_len, pc, 0, 0)) {
        ++sc->stats.auth_rejects;
        return 0;
    }
    uint64_t asid = 0ULL, code_gen = 0ULL, link_epoch = 0ULL;
    if (!sc->auth.sync_and_get_epoch(sc->auth.ctx, &asid, &code_gen, &link_epoch) ||
        asid == 0ULL) {
        ++sc->stats.auth_rejects;
        return 0;
    }
    sc->last_live_asid = asid;
    if ((uint64_t)(guest_len - 1u) > UINT64_MAX - pc) {
        ++sc->stats.auth_rejects;
        return 0;
    }
    uint64_t pfn0 = 0ULL, pfn1 = 0ULL;
    if (!sc->auth.authorize_exec_block(sc->auth.ctx, pc, guest_len, guest_bytes,
                                       0ULL, 0ULL, &pfn0, &pfn1) ||
        pfn0 == 0ULL) {
        ++sc->stats.auth_rejects;
        return 0;
    }
    const int cross = ((pc & ~0xfffULL) != ((pc + (uint64_t)(guest_len - 1u)) & ~0xfffULL));
    if (cross && (pfn1 == 0ULL || pfn1 == 0xffffffffffffffffULL)) {
        ++sc->stats.auth_rejects;
        return 0;
    }
    uint32_t slot = wafex_cir_pc_hash_find(sc, asid, pc);
    if (slot != WAFEX_CIR_SIDECAR_SLOT_NONE) {
        wafex_cir_detach_slot(sc, slot, 0);
    } else if (sc->free_top > 0u) {
        slot = sc->free_slots[--sc->free_top];
    } else {
        slot = wafex_cir_pick_victim_slot(sc);
        wafex_cir_churn_mark_evicted(sc, sc->records[slot].asid, sc->records[slot].pc);
        wafex_cir_ghost_remember(sc, &sc->records[slot]);
        wafex_cir_detach_slot(sc, slot, 0);
        ++sc->stats.evictions;
    }
    if (wafex_cir_churn_is_evicted(sc, asid, pc)) {
        ++sc->stats.miss_restages;
    }
    if (sc->cir_draft_valid && sc->cir_draft_slot == slot) {
        WafexCirSidecarDiscardDraft(sc);
    }
    wafex_cir_clear_transient_flags(sc, asid, pc);
    struct WafexCirSidecarRecord *r = &sc->records[slot];
    r->valid = 1u;
    r->promoted = 0u;
    r->has_guest_bytes = 1u;
    r->format = WAFEX_CIR_FMT_CIR4;
    r->source_kind = (source_kind == WAFEX_CIR_SRC_REAL_FEX_IR)
                         ? WAFEX_CIR_SRC_REAL_FEX_IR
                         : WAFEX_CIR_SRC_FIXTURE;
    r->has_pfn1 = cross ? 1u : 0u;
    r->clock_ref = 0u;
    r->pad0 = 0u;
    sc->chain_hint[slot] = 0u;
    sc->chain_hint2[slot] = 0u;
    r->hits = 0u;
    r->guest_len = guest_len;
    r->blob_len = cir4_len;
    r->guest_insns = guest_insns;
    r->pc = pc;
    r->asid = asid;
    r->code_gen = code_gen;
    r->link_epoch = link_epoch;
    r->pfn0 = pfn0;
    r->pfn1 = cross ? pfn1 : 0xffffffffffffffffULL;
    __builtin_memcpy(r->guest_bytes, guest_bytes, guest_len);
    __builtin_memcpy(r->blob, cir4_bytes, cir4_len);
    wafex_cir_pc_hash_insert(sc, slot);
    wafex_cir_pfn_link(sc, slot);
    sc->entry_hint[wafex_cir_jit_hint_idx_early(pc)] = slot + 1u;
    ++sc->stats.records_registered;
    if (r->source_kind == WAFEX_CIR_SRC_REAL_FEX_IR) {
        ++sc->stats.real_fex_cir4_exports;
    } else {
        ++sc->stats.fixture_cir_exports;
    }
    return 1;
}

static inline void WafexCirSidecarNotePostRaReplayHit(struct WafexCirSidecar *sc) {
    if (!sc || !sc->enabled) return;
    ++sc->stats.postra_ir_replay_hits;
}

/* Returns 1 iff promotion or forced-JIT retry requires bypassing cold CIR draft
 * capture for `pc` (so compile_snapshot MUST emit Wasm with tryCold=false). */
static inline int WafexCirSidecarShouldBypassCold(const struct WafexCirSidecar *sc,
                                                  uint64_t pc) {
    if (!sc || !sc->enabled) return 0;
    if (sc->compile_bypass_cold) return 1;
    if (sc->pending_promote_valid && sc->pending_promote_pc == pc &&
        (sc->pending_promote_asid == 0ULL || sc->last_live_asid == 0ULL ||
         sc->pending_promote_asid == sc->last_live_asid)) return 1;
    if (sc->force_jit_retry_valid && sc->force_jit_retry_pc == pc &&
        (sc->force_jit_retry_asid == 0ULL || sc->last_live_asid == 0ULL ||
         sc->force_jit_retry_asid == sc->last_live_asid)) return 1;
    if (sc->anti_churn_enabled && sc->last_live_asid != 0ULL &&
        wafex_cir_churn_is_evicted(sc, sc->last_live_asid, pc)) return 1;
    return 0;
}

/* Clears any staged out-of-band CIR draft without publishing. */
static inline void WafexCirSidecarDiscardDraft(struct WafexCirSidecar *sc) {
    if (!sc) return;
    sc->cir_draft_valid = 0u;
    sc->cir_draft_guest_len = 0u;
    sc->cir_draft_len = 0u;
    sc->cir_draft_pc = 0ULL;
    sc->cir_draft_slot = WAFEX_CIR_SIDECAR_SLOT_NONE;
}

/* Stages a real-FEX CIR3 draft into the dedicated out-of-band buffer (NOT Wasm
 * compiled_wasm, NOT published into pc_hash/records yet!). Caller returns
 * WafexSnapshotCompileCirDraft (-5) from compile_snapshot so SnapshotDispatch
 * closes the compile window FIRST, checks flush/epoch, rechecks live ASID +
 * leaf_pte (pfn0, pfn1) RX !W + full guest bytes, and only then publishes. */
static inline int WafexCirSidecarStageDraft(struct WafexCirSidecar *sc,
                                            uint64_t pc,
                                            uint32_t guest_len,
                                            const uint8_t *cir3_bytes,
                                            uint32_t cir3_len) {
    if (!sc || !sc->enabled) return 0;
    WafexCirSidecarDiscardDraft(sc);
    if (WafexCirSidecarShouldBypassCold(sc, pc)) {
        if (sc->anti_churn_enabled && sc->last_live_asid != 0ULL &&
            wafex_cir_churn_is_evicted(sc, sc->last_live_asid, pc)) {
            ++sc->stats.anti_churn_bypasses;
        }
        ++sc->stats.draft_rejected_promote;
        return 0;
    }
    if (guest_len == 0u || guest_len > WAFEX_CIR_SIDECAR_GUEST_MAX ||
        !cir3_bytes || cir3_len < WAFEX_CIR_SIDECAR_MIN_BLOB ||
        cir3_len > WAFEX_CIR_SIDECAR_BLOB_MAX) {
        ++sc->stats.draft_rejected_auth;
        return 0;
    }
    if (cir3_bytes[0] != 'C' || cir3_bytes[1] != 'I' ||
        cir3_bytes[2] != 'R' || cir3_bytes[3] != '3') {
        ++sc->stats.draft_rejected_auth;
        return 0;
    }
    if (wafex_cir_rd32(cir3_bytes + 4u) != cir3_len ||
        wafex_cir_rd64(cir3_bytes + 8u) != pc) {
        ++sc->stats.draft_rejected_auth;
        return 0;
    }
    const uint32_t guest_insns = (uint32_t)wafex_cir_rd16(cir3_bytes + 34u);
    if (guest_insns == 0u || guest_insns > 64u) {
        ++sc->stats.draft_rejected_auth;
        return 0;
    }
    /* Single-copy staging: peek an unpublished free slot (valid stays 0, free_top unchanged)
     * so deferred publish links it in place with zero second blob copy. Fall back safely to
     * cir_draft_buf when the table is full so live records are never touched while busy. */
    uint32_t dslot = WAFEX_CIR_SIDECAR_SLOT_NONE;
    uint8_t *dst = sc->cir_draft_buf;
    if (sc->free_top > 0u) {
        const uint32_t cand = sc->free_slots[sc->free_top - 1u];
        if (cand < WAFEX_CIR_SIDECAR_CAP && !sc->records[cand].valid) {
            dslot = cand;
            dst = sc->records[cand].blob;
        }
    }
    sc->cir_draft_valid = 1u;
    sc->cir_draft_pc = pc;
    sc->cir_draft_guest_len = guest_len;
    sc->cir_draft_len = cir3_len;
    sc->cir_draft_slot = dslot;
    __builtin_memcpy(dst, cir3_bytes, cir3_len);
    ++sc->stats.draft_staged;
    return 1;
}

/* Consumes a staged out-of-band CIR3 draft strictly AFTER compile_window_close
 * (compile_window_open == 0 && jit_busy == 0). Discards on flush/epoch change,
 * rejects during promotion/force_jit_retry, and rechecks live ASID + leaf_pte
 * RX !W (pfn0, pfn1) + full guest bytes before publishing (0 entries on error). */
static inline int WafexCirSidecarConsumeDeferredDraft(
    struct WafexCirSidecar *sc,
    uint64_t pc,
    const uint8_t *fetched_bytes,
    uint32_t fetched_len,
    int flush_occurred,
    int epoch_changed) {
    if (!sc || !sc->enabled) return 0;
    if (sc->compile_window_open || sc->jit_busy) {
        WafexCirSidecarDiscardDraft(sc);
        ++sc->stats.register_while_busy_violations;
        return 0;
    }
    if (!sc->cir_draft_valid) return 0;
    const uint64_t d_pc = sc->cir_draft_pc;
    const uint32_t d_glen = sc->cir_draft_guest_len;
    const uint32_t d_len = sc->cir_draft_len;
    const uint32_t d_slot = sc->cir_draft_slot;
    /* Clear valid flag unconditionally so a draft can never be replayed/leaked. */
    sc->cir_draft_valid = 0u;
    sc->cir_draft_guest_len = 0u;
    sc->cir_draft_len = 0u;
    sc->cir_draft_pc = 0ULL;
    sc->cir_draft_slot = WAFEX_CIR_SIDECAR_SLOT_NONE;

    if (flush_occurred || epoch_changed) {
        ++sc->stats.draft_discarded_flush;
        return 0;
    }
    if (WafexCirSidecarShouldBypassCold(sc, pc)) {
        if (sc->anti_churn_enabled && sc->last_live_asid != 0ULL &&
            wafex_cir_churn_is_evicted(sc, sc->last_live_asid, pc)) {
            ++sc->stats.anti_churn_bypasses;
        }
        ++sc->stats.draft_rejected_promote;
        return 0;
    }
    if (d_pc != pc || !fetched_bytes || d_glen == 0u || d_glen > fetched_len) {
        ++sc->stats.draft_rejected_auth;
        return 0;
    }
    const uint8_t *d_blob = sc->cir_draft_buf;
    uint32_t preferred_slot = WAFEX_CIR_SIDECAR_SLOT_NONE;
    if (d_slot != WAFEX_CIR_SIDECAR_SLOT_NONE) {
        if (d_slot < WAFEX_CIR_SIDECAR_CAP && !sc->records[d_slot].valid) {
            d_blob = sc->records[d_slot].blob;
            preferred_slot = d_slot;
        } else {
            ++sc->stats.draft_rejected_auth;
            return 0;
        }
    }
    if (wafex_cir_register_cir3_internal(
            sc, pc, fetched_bytes, d_glen, d_blob, d_len,
            WAFEX_CIR_SRC_REAL_FEX_IR, preferred_slot)) {
        ++sc->stats.draft_published;
        return 1;
    }
    /* Publication rejected (ASID/mapping/RX!W/bytes mismatch): 0 entries published;
     * arm one-shot force_jit_retry so the next dispatch goes straight to pure JIT. */
    ++sc->stats.draft_rejected_auth;
    uint64_t live_asid = 0ULL, live_gen = 0ULL, live_epoch = 0ULL;
    if (sc->auth.sync_and_get_epoch &&
        sc->auth.sync_and_get_epoch(sc->auth.ctx, &live_asid, &live_gen, &live_epoch)) {
        sc->force_jit_retry_valid = 1u;
        sc->force_jit_retry_asid = live_asid;
        sc->force_jit_retry_pc = pc;
    } else {
        sc->force_jit_retry_valid = 1u;
        sc->force_jit_retry_asid = 0ULL;
        sc->force_jit_retry_pc = pc;
    }
    return 0;
}

static inline void wafex_cir_sync_run_from_frame(const uint8_t *frame,
                                                 struct WafexRun *run) {
    run->pc = wafex_cir_rd64(frame + SnapshotRip);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    __builtin_memcpy(run->gpr, frame + SnapshotGpr, 16u * 8u);
    __builtin_memcpy(run->xmm, frame + SnapshotXmm, 16u * 16u);
#else
    for (size_t i = 0; i < 16u; ++i) {
        run->gpr[i] = wafex_cir_rd64(frame + SnapshotGpr + i * 8u);
        run->xmm[i][0] = wafex_cir_rd64(frame + SnapshotXmm + i * 16u);
        run->xmm[i][1] = wafex_cir_rd64(frame + SnapshotXmm + i * 16u + 8u);
    }
#endif
    run->fs_base = wafex_cir_rd64(frame + SnapshotFsBase);
    run->gs_base = wafex_cir_rd64(frame + SnapshotGsBase);
    run->mxcsr = wafex_cir_rd32(frame + SnapshotMxcsr);

    const uint8_t nzcv = frame[SnapshotFlags + 27u];
    const uint64_t sf = (uint64_t)((nzcv >> 7) & 1u);
    const uint64_t zf = (uint64_t)((nzcv >> 6) & 1u);
    const uint64_t cf = (uint64_t)(((nzcv >> 5) & 1u) ^ 1u);
    const uint64_t of = (uint64_t)((nzcv >> 4) & 1u);
    const uint32_t pf_raw = wafex_cir_rd32(frame + SnapshotParity) & 0xffu;
    const uint32_t af_raw = wafex_cir_rd32(frame + SnapshotAux);
    const uint64_t pf = (uint64_t)(wafex_cir_pop8((uint8_t)(pf_raw ^ 1u)) & 1u);
    /* Match SnapshotDispatch.c:172 verbatim: architectural AF = ((pf_raw ^ af_raw) & 16) >> 4! */
    const uint64_t af = (uint64_t)(((pf_raw ^ af_raw) >> 4) & 1u);
    const uint64_t df = (uint64_t)((frame[SnapshotFlags + 10u] >> 7) & 1u);
    const uint64_t mask = (1ULL << 0) | (1ULL << 2) | (1ULL << 4) |
                          (1ULL << 6) | (1ULL << 7) | (1ULL << 10) |
                          (1ULL << 11);
    run->flags = (run->flags & ~mask) |
                 (cf << 0) | (pf << 2) | (af << 4) |
                 (zf << 6) | (sf << 7) | (df << 10) | (of << 11);
}

#if defined(WAFEX_EXPERIMENTAL_CIR_SIDECAR) && WAFEX_EXPERIMENTAL_CIR_SIDECAR
/* WafexColdIR2BExecute declared solely in ColdIR2BExecute.h. */
#endif

static inline int wafex_cir_bytes_equal(const uint8_t *a,
                                        const uint8_t *b,
                                        uint32_t len) {
    uint32_t i = 0u;
    while (i + 8u <= len) {
        uint64_t va = 0ULL, vb = 0ULL;
        __builtin_memcpy(&va, a + i, 8u);
        __builtin_memcpy(&vb, b + i, 8u);
        if (va != vb) return 0;
        i += 8u;
    }
    while (i < len) {
        if (a[i] != b[i]) return 0;
        ++i;
    }
    return 1;
}

/* Single-pass equivalent of TryExec's pre-PTE short-circuit predicates. */
static inline enum WafexCirPreExecAuthRejectReason
wafex_cir_preexec_auth_reject_reason(
    const struct WafexCirSidecarRecord *rec,
    uint64_t live_asid,
    uint64_t live_gen,
    uint64_t live_epoch,
    const uint8_t *fetched_bytes,
    unsigned fetched_len) {
    if (!rec) return WAFEX_CIR_PREEXEC_AUTH_REJECT_OTHER;
    if (rec->asid != live_asid) return WAFEX_CIR_PREEXEC_AUTH_REJECT_ASID;
    if (rec->code_gen != live_gen) return WAFEX_CIR_PREEXEC_AUTH_REJECT_CODE_GEN;
    if (rec->link_epoch != live_epoch) return WAFEX_CIR_PREEXEC_AUTH_REJECT_LINK_EPOCH;
    if (rec->pfn0 == 0ULL) return WAFEX_CIR_PREEXEC_AUTH_REJECT_INVALID_PFN;
    if (!fetched_bytes) return WAFEX_CIR_PREEXEC_AUTH_REJECT_SNAPSHOT_MISSING;
    if (fetched_len < rec->guest_len) return WAFEX_CIR_PREEXEC_AUTH_REJECT_SNAPSHOT_SHORT;
    if (rec->has_guest_bytes &&
        !wafex_cir_bytes_equal(fetched_bytes, rec->guest_bytes, rec->guest_len)) {
        return WAFEX_CIR_PREEXEC_AUTH_REJECT_GUEST_BYTES_CHANGED;
    }
    return WAFEX_CIR_PREEXEC_AUTH_REJECT_NONE;
}

/* Strict, opt-in recovery for harmless precise-epoch changes. It applies only
 * to an immutable, single-page real-FEX CIR3 snapshot, and delegates the live
 * RX/PTE/alias/physical-byte checks to the original host authorizer. */
static inline int wafex_cir_try_strict_rebind(
    struct WafexCirSidecar *sc,
    struct WafexCirSidecarRecord *rec,
    uint64_t pc,
    uint64_t live_asid,
    uint64_t live_gen,
    uint64_t live_epoch,
    const uint8_t *fetched_bytes,
    unsigned fetched_len) {
    if (!sc || !rec || !sc->strict_rebind_enabled ||
        !sc->auth.get_coarse_code_gen || !sc->auth.strict_rebind_allowed ||
        !sc->auth.authorize_exec_block || !sc->auth.sync_and_get_epoch ||
        sc->compile_window_open || sc->jit_busy ||
        sc->force_jit_retry_valid || sc->pending_promote_valid ||
        rec->promoted || !rec->valid || rec->source_kind != WAFEX_CIR_SRC_REAL_FEX_IR ||
        rec->format != WAFEX_CIR_FMT_CIR3 || !rec->has_guest_bytes || rec->has_pfn1 ||
        rec->asid != live_asid || rec->pc != pc || rec->pfn0 == 0ULL ||
        rec->pfn1 != 0xffffffffffffffffULL ||
        rec->guest_len == 0u || rec->guest_len > WAFEX_CIR_SIDECAR_GUEST_MAX ||
        (uint64_t)(rec->guest_len - 1u) > UINT64_MAX - pc ||
        ((pc & ~0xfffULL) != ((pc + (uint64_t)(rec->guest_len - 1u)) & ~0xfffULL)) ||
        !fetched_bytes || fetched_len < rec->guest_len ||
        rec->blob_len < WAFEX_CIR_SIDECAR_MIN_BLOB ||
        rec->blob_len > WAFEX_CIR_SIDECAR_BLOB_MAX ||
        rec->blob[0] != 'C' || rec->blob[1] != 'I' ||
        rec->blob[2] != 'R' || rec->blob[3] != '3' ||
        wafex_cir_rd32(rec->blob + 4u) != rec->blob_len ||
        wafex_cir_rd64(rec->blob + 8u) != rec->pc ||
        wafex_cir_rd16(rec->blob + 34u) != rec->guest_insns ||
        rec->guest_insns == 0u || rec->guest_insns > 64u ||
        !sc->auth.strict_rebind_allowed(sc->auth.ctx)) {
        return 0;
    }
    if (!wafex_cir_bytes_equal(fetched_bytes, rec->guest_bytes, rec->guest_len)) {
        return 0;
    }

    uint64_t coarse_before = 0ULL;
    if (!sc->auth.get_coarse_code_gen(sc->auth.ctx, &coarse_before) ||
        coarse_before != rec->coarse_code_gen) {
        return 0;
    }

    uint64_t chk_pfn0 = 0ULL, chk_pfn1 = 0ULL;
    if (!sc->auth.authorize_exec_block(
            sc->auth.ctx, pc, rec->guest_len, rec->guest_bytes,
            rec->pfn0, rec->pfn1, &chk_pfn0, &chk_pfn1) ||
        chk_pfn0 != rec->pfn0 || chk_pfn1 != 0xffffffffffffffffULL) {
        return 0;
    }

    uint64_t asid_after = 0ULL, gen_after = 0ULL, epoch_after = 0ULL;
    uint64_t coarse_after = 0ULL;
    if (sc->compile_window_open || sc->jit_busy ||
        !sc->auth.strict_rebind_allowed(sc->auth.ctx) ||
        !sc->auth.sync_and_get_epoch(sc->auth.ctx, &asid_after,
                                     &gen_after, &epoch_after) ||
        asid_after != live_asid || gen_after != live_gen ||
        epoch_after != live_epoch ||
        !sc->auth.get_coarse_code_gen(sc->auth.ctx, &coarse_after) ||
        coarse_after != coarse_before || coarse_after != rec->coarse_code_gen) {
        return 0;
    }

    /* CIR3 carries no linked-target authorization. Retimestamp only this
     * record after the full page check and stable-generation confirmation. */
    rec->code_gen = live_gen;
    rec->link_epoch = live_epoch;
    ++sc->stats.strict_rebind_successes;
    return 1;
}

/* H3 W546: strict in-chain recovery for harmless precise-epoch changes
 * (chain_mode >= 3 only). Enforces the exact same single-page, real-FEX CIR3,
 * coarse_code_gen, single-vCPU, full live PTE/alias/byte authorize_exec_block,
 * and post-auth epoch-stability checks as wafex_cir_try_strict_rebind(). */
static inline int wafex_cir_try_strict_rebind_inchain(
    struct WafexCirSidecar *sc,
    struct WafexCirSidecarRecord *rec,
    uint64_t pc,
    uint64_t live_asid,
    uint64_t live_gen,
    uint64_t live_epoch,
    uint64_t *out_pfn0) {
    if (!sc || !rec || !sc->strict_rebind_enabled ||
        !sc->auth.get_coarse_code_gen || !sc->auth.strict_rebind_allowed ||
        !sc->auth.authorize_exec_block || !sc->auth.sync_and_get_epoch ||
        sc->compile_window_open || sc->jit_busy ||
        sc->force_jit_retry_valid || sc->pending_promote_valid ||
        rec->promoted || !rec->valid || rec->source_kind != WAFEX_CIR_SRC_REAL_FEX_IR ||
        rec->format != WAFEX_CIR_FMT_CIR3 || !rec->has_guest_bytes || rec->has_pfn1 ||
        rec->asid != live_asid || rec->pc != pc || rec->pfn0 == 0ULL ||
        rec->pfn1 != 0xffffffffffffffffULL ||
        rec->guest_len == 0u || rec->guest_len > WAFEX_CIR_SIDECAR_GUEST_MAX ||
        (uint64_t)(rec->guest_len - 1u) > UINT64_MAX - pc ||
        ((pc & ~0xfffULL) != ((pc + (uint64_t)(rec->guest_len - 1u)) & ~0xfffULL)) ||
        rec->blob_len < WAFEX_CIR_SIDECAR_MIN_BLOB ||
        rec->blob_len > WAFEX_CIR_SIDECAR_BLOB_MAX ||
        rec->blob[0] != 'C' || rec->blob[1] != 'I' ||
        rec->blob[2] != 'R' || rec->blob[3] != '3' ||
        wafex_cir_rd32(rec->blob + 4u) != rec->blob_len ||
        wafex_cir_rd64(rec->blob + 8u) != rec->pc ||
        wafex_cir_rd16(rec->blob + 34u) != rec->guest_insns ||
        rec->guest_insns == 0u || rec->guest_insns > 64u ||
        !sc->auth.strict_rebind_allowed(sc->auth.ctx)) {
        return 0;
    }

    uint64_t coarse_before = 0ULL;
    if (!sc->auth.get_coarse_code_gen(sc->auth.ctx, &coarse_before) ||
        coarse_before != rec->coarse_code_gen) {
        return 0;
    }

    uint64_t chk_pfn0 = 0ULL, chk_pfn1 = 0ULL;
    if (!sc->auth.authorize_exec_block(
            sc->auth.ctx, pc, rec->guest_len, rec->guest_bytes,
            rec->pfn0, rec->pfn1, &chk_pfn0, &chk_pfn1) ||
        chk_pfn0 != rec->pfn0 || chk_pfn1 != 0xffffffffffffffffULL) {
        return 0;
    }

    uint64_t asid_after = 0ULL, gen_after = 0ULL, epoch_after = 0ULL;
    uint64_t coarse_after = 0ULL;
    if (sc->compile_window_open || sc->jit_busy ||
        !sc->auth.strict_rebind_allowed(sc->auth.ctx) ||
        !sc->auth.sync_and_get_epoch(sc->auth.ctx, &asid_after,
                                     &gen_after, &epoch_after) ||
        asid_after != live_asid || gen_after != live_gen ||
        epoch_after != live_epoch ||
        !sc->auth.get_coarse_code_gen(sc->auth.ctx, &coarse_after) ||
        coarse_after != coarse_before || coarse_after != rec->coarse_code_gen) {
        return 0;
    }

    rec->code_gen = live_gen;
    rec->link_epoch = live_epoch;
    ++sc->stats.strict_rebind_successes;
    if (out_pfn0) *out_pfn0 = chk_pfn0;
    return 1;
}

/* CIR3 is a single-basic-block stream of fixed 16-byte records. This
 * conservative classifier recognizes vector arithmetic/logical/compare,
 * lane-permute, extract/align, crypto/table, and vector shift operations.
 * Loads, stores, moves, scalar conversions, and scalar-result extracts do not
 * count as vector ALU. The blob is already accepted by CIR3 execution, but
 * these bounds keep telemetry fail-closed if a test exec_fn is substituted. */
static inline int wafex_cir3_blob_has_vector_alu(
    const struct WafexCirSidecarRecord *rec) {
    if (!rec || rec->format != WAFEX_CIR_FMT_CIR3 ||
        rec->blob_len < (uint32_t)WAFEX_CIR3_HEADER_BYTES ||
        rec->blob_len > WAFEX_CIR_SIDECAR_BLOB_MAX ||
        rec->blob[0] != 'C' || rec->blob[1] != 'I' ||
        rec->blob[2] != 'R' || rec->blob[3] != '3' ||
        wafex_cir_rd32(rec->blob + 4u) != rec->blob_len) {
        return 0;
    }
    const uint32_t rec_count = wafex_cir_rd32(rec->blob + 36u);
    if (rec_count > (uint32_t)WAFEX_CIR3_MAX_RECORDS ||
        (uint32_t)WAFEX_CIR3_HEADER_BYTES +
                rec_count * (uint32_t)WAFEX_CIR3_RECORD_BYTES != rec->blob_len) {
        return 0;
    }
    for (uint32_t i = 0u; i < rec_count; ++i) {
        const uint8_t *oprec = rec->blob + (size_t)WAFEX_CIR3_HEADER_BYTES +
            (size_t)i * (size_t)WAFEX_CIR3_RECORD_BYTES;
        switch (oprec[0]) {
        case WAFEX_CIR3_OP_VEC_XOR:
        case WAFEX_CIR3_OP_VEC_AND:
        case WAFEX_CIR3_OP_VEC_OR:
        case WAFEX_CIR3_OP_VEC_ZIP_LO:
        case WAFEX_CIR3_OP_VEC_ZIP_HI:
        case WAFEX_CIR3_OP_VEC_CMPEQ_B:
        case WAFEX_CIR3_OP_VEC_ADD_I:
        case WAFEX_CIR3_OP_VEC_SUB_I:
        case WAFEX_CIR3_OP_VEC_EXTR:
        case WAFEX_CIR3_OP_VEC_BSL:
        case WAFEX_CIR3_OP_VEC_SHIFT_I:
            return 1;
        case WAFEX_CIR3_OP_VEC_ALU_EXT:
            /* fm 90/91 are vector immediates, not an ALU operation. */
            if (oprec[5] < 90u) return 1;
            break;
        default:
            break;
        }
    }
    return 0;
}

/* Called only from TryExec's committed-success branch. CIR3 must report the
 * full guest instruction count: a partial test executor result is excluded. */
static inline void wafex_cir_note_committed_range_success(
    struct WafexCirSidecar *sc,
    const struct WafexCirSidecarRecord *rec,
    uint64_t guest_pc,
    uint32_t completed_insns) {
    if (!sc || !rec) return;
    struct WafexCirExecRangeStats *m = &sc->exec_range_stats;
    if (!m->enabled ||
        rec->source_kind != WAFEX_CIR_SRC_REAL_FEX_IR ||
        rec->format != WAFEX_CIR_FMT_CIR3 ||
        completed_insns == 0u || completed_insns != rec->guest_insns ||
        guest_pc < m->start_pc || guest_pc >= m->end_pc) {
        return;
    }
    ++m->cir3_blocks;
    m->guest_insns += completed_insns;
    if (wafex_cir3_blob_has_vector_alu(rec)) ++m->vector_alu_blocks;
}

/* Computes validated guest instruction count for a CIR4 header already checked by
 * wafex_cir_validate_cir4_header(). Rejects any block with guest_insns > 64 or sum == 0. */
static inline uint32_t wafex_cir4_guest_insns_from_header(
    const uint8_t *b,
    uint8_t nb) {
    uint32_t sum = 0u;
    for (uint8_t i = 0u; i < nb; ++i) {
        const uint32_t bi = (uint32_t)b[(size_t)WAFEX_CIR4_HDR_BYTES + (size_t)i * (size_t)WAFEX_CIR4_BLK_BYTES + 7u];
        if (bi > (uint32_t)WAFEX_CIR3_MAX_GUEST_INSNS) return 0u;
        sum += bi;
    }
    if (sum == 0u) return 0u;
    if (sum <= 64u) return sum;
    const uint32_t entry = (uint32_t)b[(size_t)WAFEX_CIR4_HDR_BYTES + 7u];
    return (entry > 0u && entry <= 64u) ? entry : 64u;
}

/* H3 W530/W531: strict opt-in cross-ASID (pfn0, pc) CIR3/CIR4 rebind across
 * fork/exec process transitions. Single 4-level PTE walk; resets hits on
 * cross-ASID rebind; checks post-auth epoch stability before mutating. */
static inline uint32_t wafex_cir_try_cross_asid_pfn_rebind(
    struct WafexCirSidecar *sc,
    uint64_t pc,
    uint64_t live_asid,
    uint64_t live_gen,
    uint64_t live_epoch,
    const uint8_t *fetched_bytes,
    unsigned fetched_len) {
    if (!sc || !sc->strict_rebind_enabled ||
        !sc->auth.strict_rebind_allowed || !sc->auth.authorize_exec_block ||
        !sc->auth.sync_and_get_epoch ||
        sc->compile_window_open || sc->jit_busy ||
        sc->force_jit_retry_valid || sc->pending_promote_valid ||
        !fetched_bytes || fetched_len == 0u ||
        !sc->auth.strict_rebind_allowed(sc->auth.ctx)) {
        return WAFEX_CIR_SIDECAR_SLOT_NONE;
    }
    const uint32_t single_page_avail = (uint32_t)(0x1000ULL - (pc & 0xfffULL));
    uint32_t probe_len = fetched_len < single_page_avail ? fetched_len : single_page_avail;
    if (probe_len > WAFEX_CIR_SIDECAR_GUEST_MAX) probe_len = WAFEX_CIR_SIDECAR_GUEST_MAX;
    uint64_t live_pfn0 = 0ULL, dummy_pfn1 = 0ULL;
    if (!sc->auth.authorize_exec_block(
            sc->auth.ctx, pc, probe_len, fetched_bytes,
            0ULL, 0xffffffffffffffffULL, &live_pfn0, &dummy_pfn1) ||
        live_pfn0 == 0ULL || dummy_pfn1 != 0xffffffffffffffffULL) {
        return WAFEX_CIR_SIDECAR_SLOT_NONE;
    }
    const uint32_t b = wafex_cir_pfn_bucket(live_pfn0);
    for (uint32_t cur = sc->pfn0_heads[b];
         cur != WAFEX_CIR_SIDECAR_SLOT_NONE;
         cur = sc->records[cur].pfn0_next) {
        struct WafexCirSidecarRecord *r = &sc->records[cur];
        if (!r->valid || r->promoted ||
            r->source_kind != WAFEX_CIR_SRC_REAL_FEX_IR ||
            r->has_pfn1 || r->pfn1 != 0xffffffffffffffffULL ||
            r->pfn0 != live_pfn0 || r->pc != pc ||
            !r->has_guest_bytes || r->guest_len == 0u ||
            r->guest_len > probe_len ||
            r->guest_len > WAFEX_CIR_SIDECAR_GUEST_MAX ||
            r->guest_len > fetched_len ||
            (uint64_t)(r->guest_len - 1u) > UINT64_MAX - pc ||
            ((pc & ~0xfffULL) != ((pc + (uint64_t)(r->guest_len - 1u)) & ~0xfffULL)) ||
            r->blob_len < WAFEX_CIR_SIDECAR_MIN_BLOB ||
            r->blob_len > WAFEX_CIR_SIDECAR_BLOB_MAX ||
            r->guest_insns == 0u || r->guest_insns > 64u) {
            continue;
        }
        int hdr_ok = 0;
        if (r->format == WAFEX_CIR_FMT_CIR3) {
            hdr_ok = (r->blob[0] == 'C' && r->blob[1] == 'I' &&
                      r->blob[2] == 'R' && r->blob[3] == '3' &&
                      wafex_cir_rd32(r->blob + 4u) == r->blob_len &&
                      wafex_cir_rd64(r->blob + 8u) == r->pc &&
                      wafex_cir_rd16(r->blob + 34u) == r->guest_insns);
        } else if (r->format == WAFEX_CIR_FMT_CIR4) {
            uint8_t nb = 0u, max_steps = 0u;
            hdr_ok = wafex_cir_validate_cir4_header(
                         r->blob, r->blob_len, r->pc, &nb, &max_steps) &&
                     wafex_cir4_guest_insns_from_header(r->blob, nb) == r->guest_insns;
        }
        if (!hdr_ok) continue;
        if (!wafex_cir_bytes_equal(fetched_bytes, r->guest_bytes, r->guest_len)) {
            continue;
        }
        uint64_t asid_after = 0ULL, gen_after = 0ULL, epoch_after = 0ULL;
        if (sc->compile_window_open || sc->jit_busy ||
            !sc->auth.strict_rebind_allowed(sc->auth.ctx) ||
            !sc->auth.sync_and_get_epoch(sc->auth.ctx, &asid_after,
                                         &gen_after, &epoch_after) ||
            asid_after != live_asid || gen_after != live_gen ||
            epoch_after != live_epoch) {
            return WAFEX_CIR_SIDECAR_SLOT_NONE;
        }
        if (r->asid != live_asid) {
            r->hits = 0u;
        }
        wafex_cir_pc_hash_remove_slot(sc, cur, r->asid, r->pc);
        r->asid = live_asid;
        r->code_gen = live_gen;
        r->link_epoch = live_epoch;
        wafex_cir_pc_hash_insert(sc, cur);
        sc->entry_hint[wafex_cir_jit_hint_idx_early(pc)] = cur + 1u;
        ++sc->stats.strict_rebind_successes;
        return cur;
    }
    return WAFEX_CIR_SIDECAR_SLOT_NONE;
}

static inline uint32_t wafex_cir_jit_hint_idx(uint64_t pc) {
    const unsigned shift = 64u - 10u; /* WAFEX_CIR_JIT_HINT_CAP == 1024 */
    return (uint32_t)((pc * UINT64_C(0x9e3779b97f4a7c15)) >> shift) &
           WAFEX_CIR_JIT_HINT_MASK;
}

/* Records a validated, non-writable persistent JIT block for fast CIR->JIT
 * handoff under matching (live_asid, snap_epoch, pc, mode). SnapshotDispatch
 * still verifies inline_epoch_is_clean() and bind_tail_source() before entry. */
static inline void WafexCirSidecarNoteJitHint(struct WafexCirSidecar *sc,
                                              uint64_t pc,
                                              uint64_t snap_epoch,
                                              uint64_t handle,
                                              uint64_t table_slot,
                                              uint32_t count,
                                              uint32_t mode,
                                              void *fn) {
    if (!sc || !sc->enabled || sc->chain_enabled < 2u ||
        snap_epoch == 0ULL || snap_epoch == UINT64_MAX ||
        handle == 0ULL || table_slot == 0ULL || table_slot > 0xffffffffULL ||
        count == 0u || !fn) {
        return;
    }
    uint64_t live_asid = 0ULL, live_gen = 0ULL, live_epoch = 0ULL;
    if (!sc->auth.sync_and_get_epoch ||
        !sc->auth.sync_and_get_epoch(sc->auth.ctx, &live_asid, &live_gen, &live_epoch) ||
        live_asid == 0ULL) {
        return;
    }
    sc->last_live_asid = live_asid;
    struct WafexCirJitHint *h = &sc->jit_hints[wafex_cir_jit_hint_idx(pc)];
    h->asid = live_asid;
    h->epoch = snap_epoch;
    h->pc = pc;
    h->handle = handle;
    h->table_slot = table_slot;
    h->count = count;
    h->mode = mode;
    h->fn = fn;
}

/* Called directly by SnapshotDispatch.c on every real block entry after a
 * persistent JIT cache miss (covers ordinary CALL/JMP/loop transitions!).
 * When out_handoff is non-NULL (SnapshotDispatch internal fast path), skips
 * dead run->gpr/xmm copies on intra-loop exits and returns
 * WAFEX_CIR_STEP_HANDOFF_JIT on matching promoted/declined-JIT hints. */
static inline enum WafexCirStepResult WafexCirSidecarTryExecFast(
    struct WafexCirSidecar *sc,
    uint8_t *frame,
    size_t frame_size,
    struct WafexRun *run,
    const uint8_t *fetched_bytes,
    unsigned fetched_len,
    uint64_t snap_epoch,
    uint32_t chaining_mode,
    enum WafexStop *out_stop,
    struct WafexCirJitHint *out_handoff) {
    *out_stop = WafexSlice;
    if (out_handoff) out_handoff->fn = 0;
    if (!sc || !sc->enabled || !frame || frame_size < SnapshotFrameSize ||
        !run || run->budget == 0u) {
        return WAFEX_CIR_STEP_FALLBACK_JIT;
    }
    if (run->irq && *run->irq) {
        *out_stop = WafexInterrupted;
        return WAFEX_CIR_STEP_EXECUTED;
    }
    if ((run->flags & 0x100ULL) != 0ULL || frame[SnapshotFlags + 8u] != 0u) {
        return WAFEX_CIR_STEP_FALLBACK_JIT;
    }
    uint64_t live_asid = 0ULL, live_gen = 0ULL, live_epoch = 0ULL;
    if (!sc->auth.sync_and_get_epoch ||
        !sc->auth.sync_and_get_epoch(sc->auth.ctx, &live_asid, &live_gen, &live_epoch) ||
        live_asid == 0ULL) {
        return WAFEX_CIR_STEP_FALLBACK_JIT;
    }
    sc->last_live_asid = live_asid;
    const uint32_t chain_mode = sc->chain_enabled;
    const int no_fetch_fast = (!fetched_bytes && out_handoff != 0 && chain_mode >= 3u);
    if (!fetched_bytes && !no_fetch_fast) {
        return WAFEX_CIR_STEP_FALLBACK_JIT;
    }
    if (no_fetch_fast) {
        if (snap_epoch == 0ULL) return WAFEX_CIR_STEP_FALLBACK_JIT;
        /* Preserve JIT priority (Desktop #63): yield to normal JIT dispatch
         * whenever jit_hints already tracks a live block at run->pc. */
        const struct WafexCirJitHint *jh =
            &sc->jit_hints[wafex_cir_jit_hint_idx(run->pc)];
        if (jh->asid == live_asid && jh->epoch == snap_epoch &&
            jh->pc == run->pc && jh->mode == chaining_mode &&
            jh->fn && jh->handle && jh->table_slot && jh->count > 0u) {
            return WAFEX_CIR_STEP_FALLBACK_JIT;
        }
    }

    uint32_t slot = WAFEX_CIR_SIDECAR_SLOT_NONE;
    {
        const uint32_t eh = sc->entry_hint[wafex_cir_jit_hint_idx(run->pc)];
        if (eh != 0u && eh <= WAFEX_CIR_SIDECAR_CAP) {
            const uint32_t cand = eh - 1u;
            const struct WafexCirSidecarRecord *cr = &sc->records[cand];
            if (cr->valid && cr->asid == live_asid && cr->pc == run->pc) {
                slot = cand;
            }
        }
    }
    if (slot == WAFEX_CIR_SIDECAR_SLOT_NONE) {
        slot = wafex_cir_pc_hash_find(sc, live_asid, run->pc);
        if (slot != WAFEX_CIR_SIDECAR_SLOT_NONE) {
            sc->entry_hint[wafex_cir_jit_hint_idx(run->pc)] = slot + 1u;
        }
    }
    int rebound = 0;
    if (slot == WAFEX_CIR_SIDECAR_SLOT_NONE) {
        if (no_fetch_fast) return WAFEX_CIR_STEP_FALLBACK_JIT;
        slot = wafex_cir_try_cross_asid_pfn_rebind(
            sc, run->pc, live_asid, live_gen, live_epoch,
            fetched_bytes, fetched_len);
        if (slot == WAFEX_CIR_SIDECAR_SLOT_NONE) return WAFEX_CIR_STEP_FALLBACK_JIT;
        rebound = 1;
    }
    struct WafexCirSidecarRecord *rec = &sc->records[slot];

    /* Fail-closed staleness, PFN identity & full-byte authorization check via kwfex.
     * In no_fetch_fast mode (post-JIT direct CIR entry), fetched_bytes is NULL so
     * rec->has_guest_bytes MUST be set and authorize_exec_block() below verifies
     * rec->guest_bytes directly against live RX !W guest physical memory. */
    enum WafexCirPreExecAuthRejectReason reject_reason;
    if (rebound) {
        reject_reason = WAFEX_CIR_PREEXEC_AUTH_REJECT_NONE;
    } else if (no_fetch_fast) {
        if (rec->asid != live_asid) {
            reject_reason = WAFEX_CIR_PREEXEC_AUTH_REJECT_ASID;
        } else if (rec->code_gen != live_gen) {
            reject_reason = WAFEX_CIR_PREEXEC_AUTH_REJECT_CODE_GEN;
        } else if (rec->link_epoch != live_epoch) {
            reject_reason = WAFEX_CIR_PREEXEC_AUTH_REJECT_LINK_EPOCH;
        } else if (rec->pfn0 == 0ULL) {
            reject_reason = WAFEX_CIR_PREEXEC_AUTH_REJECT_INVALID_PFN;
        } else if (!rec->has_guest_bytes || rec->guest_len == 0u ||
                   rec->guest_len > WAFEX_CIR_SIDECAR_GUEST_MAX) {
            reject_reason = WAFEX_CIR_PREEXEC_AUTH_REJECT_SNAPSHOT_MISSING;
        } else {
            reject_reason = WAFEX_CIR_PREEXEC_AUTH_REJECT_NONE;
        }
    } else {
        reject_reason = wafex_cir_preexec_auth_reject_reason(
            rec, live_asid, live_gen, live_epoch, fetched_bytes, fetched_len);
    }
    if (!rebound &&
        (reject_reason == WAFEX_CIR_PREEXEC_AUTH_REJECT_CODE_GEN ||
         reject_reason == WAFEX_CIR_PREEXEC_AUTH_REJECT_LINK_EPOCH)) {
        if (no_fetch_fast) {
            if (rec->has_guest_bytes) {
                rebound = wafex_cir_try_strict_rebind_inchain(
                    sc, rec, run->pc, live_asid, live_gen, live_epoch, 0);
            }
            /* Never detach on stale precise epoch when no fetched_bytes snapshot
             * is present; yield to the full path so strict rebind can recover. */
            if (!rebound) return WAFEX_CIR_STEP_FALLBACK_JIT;
        } else {
            rebound = wafex_cir_try_strict_rebind(
                sc, rec, run->pc, live_asid, live_gen, live_epoch,
                fetched_bytes, fetched_len);
        }
        if (rebound) reject_reason = WAFEX_CIR_PREEXEC_AUTH_REJECT_NONE;
    }
    int auth_ok = reject_reason == WAFEX_CIR_PREEXEC_AUTH_REJECT_NONE;
    if (auth_ok && !rebound) {
        uint64_t chk_pfn0 = 0ULL, chk_pfn1 = 0ULL;
        auth_ok = sc->auth.authorize_exec_block(
            sc->auth.ctx, run->pc, rec->guest_len,
            rec->has_guest_bytes ? rec->guest_bytes : fetched_bytes,
            rec->pfn0, rec->pfn1, &chk_pfn0, &chk_pfn1);
        if (!auth_ok) {
            reject_reason = WAFEX_CIR_PREEXEC_AUTH_REJECT_PTE_AUTH_FAILED;
        } else if (chk_pfn0 != rec->pfn0 ||
                   (rec->has_pfn1 && chk_pfn1 != rec->pfn1)) {
            auth_ok = 0;
            reject_reason = WAFEX_CIR_PREEXEC_AUTH_REJECT_PFN_MISMATCH;
        }
    }
    if (!auth_ok) {
        wafex_cir_detach_slot(sc, slot, 1);
        ++sc->stats.invalidated_before_exec;
        ++sc->stats.auth_rejects;
        if (reject_reason == WAFEX_CIR_PREEXEC_AUTH_REJECT_NONE ||
            reject_reason >= WAFEX_CIR_PREEXEC_AUTH_REJECT_REASON_COUNT) {
            reject_reason = WAFEX_CIR_PREEXEC_AUTH_REJECT_OTHER;
        }
        ++sc->stats.preexec_auth_reject[reject_reason];
        return WAFEX_CIR_STEP_FALLBACK_JIT;
    }

    /* One-shot forced pure-JIT retry guard (prevents livelock after below-budget
     * or failed fallback — NEVER accepts a second CIR result on the retry!). */
    if (sc->force_jit_retry_valid && sc->force_jit_retry_pc == run->pc &&
        (sc->force_jit_retry_asid == 0ULL || sc->force_jit_retry_asid == live_asid)) {
        sc->force_jit_retry_valid = 0u;
        sc->force_jit_retry_asid = 0ULL;
        sc->force_jit_retry_pc = 0ULL;
        return WAFEX_CIR_STEP_FALLBACK_JIT;
    }

    /* wafex-owned promotion decision: request promotion now, but increment
     * promoted_entries ONLY after SnapshotDispatch confirms real JIT install! */
    if (rec->promoted) return WAFEX_CIR_STEP_FALLBACK_JIT;
    if (rec->hits >= sc->promote_threshold) {
        sc->pending_promote_valid = 1u;
        sc->pending_promote_asid = live_asid;
        sc->pending_promote_pc = run->pc;
        ++sc->stats.promote_requests;
        ++sc->stats.fallback_jit;
        return WAFEX_CIR_STEP_FALLBACK_JIT;
    }

    const uint64_t chain_page0 = run->pc & ~0xfffULL;
    const uint64_t chain_pfn0 = rec->pfn0;
    const uint32_t chain_max = (chain_mode >= 3u) ? 512u : ((chain_mode >= 2u) ? 256u : 32u);
    uint64_t auth_pages_va[32];
    uint64_t auth_pages_pfn[32];
    uint32_t auth_pages_cnt = 1u;
    if (chain_mode >= 2u) {
        __builtin_memset(auth_pages_pfn, 0, sizeof(auth_pages_pfn));
        const uint32_t aidx0 = (uint32_t)((chain_page0 >> 12) & 31u);
        auth_pages_va[aidx0] = chain_page0;
        auth_pages_pfn[aidx0] = chain_pfn0;
    }
    uint32_t chain_steps = 0u;
    const int skip_run_gpr_sync = (out_handoff != 0 && chain_mode >= 2u && !sc->auth.exec_fn);
    const int defer_run_sync = (chain_mode >= 3u) || skip_run_gpr_sync;

    for (;;) {
        const uint32_t step_budget = run->budget > WAFEX_CIR_SIDECAR_MAX_STEP
            ? WAFEX_CIR_SIDECAR_MAX_STEP : (uint32_t)run->budget;
        if (rec->guest_insns > step_budget) {
            if (chain_steps > 0u) {
                if (defer_run_sync) wafex_cir_sync_run_from_frame(frame, run);
                *out_stop = (run->irq && *run->irq) ? WafexInterrupted : WafexSlice;
                return WAFEX_CIR_STEP_EXECUTED;
            }
            /* Force pure-JIT retry on this PC (zero side effects, zero livelock). */
            sc->force_jit_retry_valid = 1u;
            sc->force_jit_retry_asid = live_asid;
            sc->force_jit_retry_pc = run->pc;
            ++sc->stats.fallback_jit;
            return WAFEX_CIR_STEP_FALLBACK_JIT;
        }

        if (sc->auth.exec_fn) {
            wafex_cir_wr32(frame + SnapshotBudget, step_budget);
        }
        struct WafexCirExecResultMirror cres = {0};
        int ok = 0;
        if (sc->auth.exec_fn) {
            ok = sc->auth.exec_fn(frame, frame_size, rec->blob, rec->blob_len,
                                  step_budget, &sc->auth.mem_ops, &cres);
        } else {
#if defined(WAFEX_EXPERIMENTAL_CIR_SIDECAR) && WAFEX_EXPERIMENTAL_CIR_SIDECAR
            if (sc->preval_enabled && rec->format == WAFEX_CIR_FMT_CIR3) {
                if ((rec->pad0 & 0x80u) == 0u) {
                    uint32_t vflags = 0u;
                    if (WafexColdIR2BValidateCir3(rec->blob, rec->blob_len, &vflags) == 0u) {
                        rec->pad0 = (uint8_t)(0x80u | (vflags & 0x1fu));
                    }
                }
                if ((rec->pad0 & 0x80u) != 0u) {
                    ok = WafexColdIR2BExecuteValidated(
                        frame, frame_size, rec->blob, rec->blob_len,
                        step_budget, (uint32_t)(rec->pad0 & 0x1fu),
                        &sc->auth.mem_ops, &cres);
                    ++sc->stats.preval_hits;
                } else {
                    ok = WafexColdIR2BExecute(frame, frame_size, rec->blob, rec->blob_len,
                                              step_budget, &sc->auth.mem_ops, &cres);
                }
            } else {
                ok = WafexColdIR2BExecute(frame, frame_size, rec->blob, rec->blob_len,
                                          step_budget, &sc->auth.mem_ops, &cres);
            }
#else
            ok = 0;
#endif
        }
        if (ok && cres.status == WAFEX_CIR_SIDECAR_STATUS_OK &&
            cres.completed_insns > 0u && cres.completed_insns <= run->budget) {
            const uint64_t tr_b_pc = run->pc;
            const uint64_t tr_b_budget = run->budget;
            const uint64_t tr_b_retired = run->retired;
            if (sc->auth.exec_fn) {
                wafex_cir_wr64(frame + SnapshotRip, cres.next_rip);
            }
            if (defer_run_sync) {
                run->pc = cres.next_rip;
            } else {
                wafex_cir_sync_run_from_frame(frame, run);
            }
            run->budget -= cres.completed_insns;
            run->retired += cres.completed_insns;
            run->blocks += 1u;
            if (!defer_run_sync) {
                wafex_cir_record_trace(sc, WAFEX_CIR_TRACE_CIR_EXEC,
                                       cres.completed_insns, cres.next_rip,
                                       tr_b_pc, run->pc,
                                       tr_b_budget, run->budget,
                                       tr_b_retired, run->retired);
            }
            ++rec->hits;
            rec->clock_ref = 1u;
            if (rec->format == WAFEX_CIR_FMT_CIR4) {
                ++sc->stats.cir4_blocks_executed;
                sc->stats.cir4_insns_executed += cres.completed_insns;
            } else {
                ++sc->stats.blocks_executed;
                sc->stats.insns_executed += cres.completed_insns;
            }
            /* Independent opt-in measurement. This runs only after the CIR result
             * and SnapshotFrame/guest retirement state were committed above. */
            if (sc->exec_range_stats.enabled) {
                wafex_cir_note_committed_range_success(
                    sc, rec, tr_b_pc, cres.completed_insns);
            }
            /* Drain post-retire invalidations, eagerly detach stale entry, and re-poll IRQ.
             * H3 W541: in chain_mode>=3 on a prevalidated zero-write CIR3 block
             * (pad0 & 0x82 == 0x80, no exec_fn override), no guest store/SMC/PT
             * mutation occurred on this single vCPU, so skip redundant epoch poll. */
            int epoch_ok = 1;
            if (!(chain_mode >= 3u && !sc->auth.exec_fn &&
                  rec->format == WAFEX_CIR_FMT_CIR3 &&
                  (rec->pad0 & 0x82u) == 0x80u)) {
                uint64_t a2 = 0ULL, g2 = 0ULL, e2 = 0ULL;
                epoch_ok =
                    sc->auth.sync_and_get_epoch(sc->auth.ctx, &a2, &g2, &e2) &&
                    a2 == live_asid && g2 == live_gen && e2 == live_epoch;
            }
            if (!epoch_ok) {
                if (rec->valid && rec->asid == live_asid && rec->pc == tr_b_pc &&
                    rec->code_gen == live_gen && rec->link_epoch == live_epoch) {
                    wafex_cir_detach_slot(sc, slot, 1);
                    ++sc->stats.invalidated_before_exec;
                }
                if (chain_mode != 0u) ++sc->stats.chain_exit_stale_epoch;
                if (defer_run_sync) wafex_cir_sync_run_from_frame(frame, run);
                *out_stop = (run->irq && *run->irq) ? WafexInterrupted : WafexSlice;
                return WAFEX_CIR_STEP_EXECUTED;
            }
            if (run->irq && *run->irq) {
                if (chain_mode != 0u) ++sc->stats.chain_exit_other;
                if (defer_run_sync) wafex_cir_sync_run_from_frame(frame, run);
                *out_stop = WafexInterrupted;
                return WAFEX_CIR_STEP_EXECUTED;
            }
            /* H3 W535/W536/W545/W546: opt-in CIR->CIR direct chain (MIT).
             * mode 1: same-page/same-epoch, max 32 steps.
             * mode 2: cross-page (direct-mapped 32-page auth cache) + 1-slot hint, max 256 steps.
             * mode 3: +deferred run sync + 2-way hint + in-chain strict rebind, max 512 steps.
             * Breaks cleanly to outer dispatch on any miss, promotion, cross-page block,
             * coarse-epoch change, IRQ/TF, or auth failure. */
            if (chain_mode != 0u) {
                if (run->budget == 0u) {
                    ++sc->stats.chain_exit_budget;
                } else if (chain_steps >= chain_max) {
                    ++sc->stats.chain_exit_max_steps;
                } else if (rec->has_pfn1 || chain_pfn0 == 0ULL ||
                           (run->flags & 0x100ULL) != 0ULL || frame[SnapshotFlags + 8u] != 0u ||
                           (sc->force_jit_retry_valid && sc->force_jit_retry_pc == run->pc &&
                            (sc->force_jit_retry_asid == 0ULL || sc->force_jit_retry_asid == live_asid))) {
                    ++sc->stats.chain_exit_other;
                } else {
                    const uint64_t cur_page = tr_b_pc & ~0xfffULL;
                    const uint64_t next_page = run->pc & ~0xfffULL;
                    if (chain_mode < 2u && next_page != chain_page0) {
                        ++sc->stats.chain_exit_other;
                    } else {
                        uint32_t next_slot = WAFEX_CIR_SIDECAR_SLOT_NONE;
                        int used_hint = 0;
                        if (chain_mode >= 2u) {
                            const uint32_t hint = sc->chain_hint[slot];
                            if (hint != 0u && hint <= WAFEX_CIR_SIDECAR_CAP) {
                                const uint32_t hslot = hint - 1u;
                                const struct WafexCirSidecarRecord *hr = &sc->records[hslot];
                                if (hr->valid && hr->asid == live_asid && hr->pc == run->pc) {
                                    next_slot = hslot;
                                    used_hint = 1;
                                }
                            }
                            if (next_slot == WAFEX_CIR_SIDECAR_SLOT_NONE && chain_mode >= 3u) {
                                const uint32_t hint2 = sc->chain_hint2[slot];
                                if (hint2 != 0u && hint2 <= WAFEX_CIR_SIDECAR_CAP) {
                                    const uint32_t hslot2 = hint2 - 1u;
                                    const struct WafexCirSidecarRecord *hr2 = &sc->records[hslot2];
                                    if (hr2->valid && hr2->asid == live_asid && hr2->pc == run->pc) {
                                        next_slot = hslot2;
                                        used_hint = 1;
                                    }
                                }
                            }
                        }
                        if (next_slot == WAFEX_CIR_SIDECAR_SLOT_NONE) {
                            next_slot = wafex_cir_pc_hash_find(sc, live_asid, run->pc);
                        }
                        if (next_slot == WAFEX_CIR_SIDECAR_SLOT_NONE ||
                            !sc->records[next_slot].valid ||
                            sc->records[next_slot].asid != live_asid) {
                            ++sc->stats.chain_exit_miss;
                            if (skip_run_gpr_sync && snap_epoch != 0ULL &&
                                run->budget > 0u && !(run->irq && *run->irq) &&
                                (run->flags & 0x100ULL) == 0ULL &&
                                frame[SnapshotFlags + 8u] == 0u) {
                                const struct WafexCirJitHint *jh =
                                    &sc->jit_hints[wafex_cir_jit_hint_idx(run->pc)];
                                if (jh->asid == live_asid && jh->epoch == snap_epoch &&
                                    jh->pc == run->pc && jh->mode == chaining_mode &&
                                    jh->fn && jh->handle && jh->table_slot &&
                                    jh->count > 0u && jh->count <= run->budget) {
                                    *out_handoff = *jh;
                                    ++sc->stats.miss_jit_handoff_hits;
                                    *out_stop = WafexSlice;
                                    return WAFEX_CIR_STEP_HANDOFF_JIT;
                                }
                            }
                            ++sc->stats.miss_cold;
                        } else {
                            struct WafexCirSidecarRecord *next_rec = &sc->records[next_slot];
                            if (next_rec->promoted || next_rec->hits >= sc->promote_threshold) {
                                ++sc->stats.chain_exit_promoted;
                                if (next_rec->promoted && skip_run_gpr_sync &&
                                    snap_epoch != 0ULL && run->budget > 0u &&
                                    !(run->irq && *run->irq) &&
                                    (run->flags & 0x100ULL) == 0ULL &&
                                    frame[SnapshotFlags + 8u] == 0u) {
                                    const struct WafexCirJitHint *jh =
                                        &sc->jit_hints[wafex_cir_jit_hint_idx(run->pc)];
                                    if (jh->asid == live_asid && jh->epoch == snap_epoch &&
                                        jh->pc == run->pc && jh->mode == chaining_mode &&
                                        jh->fn && jh->handle && jh->table_slot &&
                                        jh->count > 0u && jh->count <= run->budget) {
                                        *out_handoff = *jh;
                                        ++sc->stats.promoted_handoff_hits;
                                        *out_stop = WafexSlice;
                                        return WAFEX_CIR_STEP_HANDOFF_JIT;
                                    }
                                }
                            } else if (next_rec->has_pfn1 || next_rec->pfn0 == 0ULL) {
                                ++sc->stats.chain_exit_other;
                            } else {
                                int epoch_match = (next_rec->code_gen == live_gen &&
                                                   next_rec->link_epoch == live_epoch);
                                int page_ok = 0;
                                int rebound_inchain = 0;
                                if (!epoch_match && chain_mode >= 3u) {
                                    uint64_t r_pfn0 = 0ULL;
                                    if (wafex_cir_try_strict_rebind_inchain(
                                            sc, next_rec, run->pc, live_asid, live_gen,
                                            live_epoch, &r_pfn0)) {
                                        epoch_match = 1;
                                        page_ok = 1;
                                        rebound_inchain = 1;
                                        const uint32_t aidx = (uint32_t)((next_page >> 12) & 31u);
                                        if (auth_pages_pfn[aidx] == 0ULL && auth_pages_cnt < 32u) {
                                            auth_pages_va[aidx] = next_page;
                                            auth_pages_pfn[aidx] = r_pfn0;
                                            ++auth_pages_cnt;
                                        } else if (auth_pages_va[aidx] == next_page) {
                                            auth_pages_pfn[aidx] = r_pfn0;
                                        }
                                    }
                                }
                                if (!epoch_match) {
                                    ++sc->stats.chain_exit_stale_epoch;
                                } else {
                                    if (!page_ok) {
                                        if (chain_mode < 2u) {
                                            page_ok = (next_rec->pfn0 == chain_pfn0);
                                        } else {
                                            const uint32_t aidx = (uint32_t)((next_page >> 12) & 31u);
                                            if (auth_pages_pfn[aidx] == next_rec->pfn0 &&
                                                auth_pages_va[aidx] == next_page) {
                                                page_ok = 1;
                                            } else if (auth_pages_cnt < 32u &&
                                                       next_rec->has_guest_bytes &&
                                                       sc->auth.authorize_exec_block) {
                                                uint64_t cp0 = 0ULL, cp1 = 0ULL;
                                                if (sc->auth.authorize_exec_block(
                                                        sc->auth.ctx, run->pc, next_rec->guest_len,
                                                        next_rec->guest_bytes, next_rec->pfn0,
                                                        next_rec->pfn1, &cp0, &cp1) &&
                                                    cp0 == next_rec->pfn0) {
                                                    uint64_t a3 = 0ULL, g3 = 0ULL, e3 = 0ULL;
                                                    if (sc->auth.sync_and_get_epoch(sc->auth.ctx, &a3, &g3, &e3) &&
                                                        a3 == live_asid && g3 == live_gen && e3 == live_epoch) {
                                                        auth_pages_va[aidx] = next_page;
                                                        auth_pages_pfn[aidx] = cp0;
                                                        ++auth_pages_cnt;
                                                        page_ok = 1;
                                                    }
                                                }
                                            }
                                        }
                                    }
                                    if (!page_ok) {
                                        ++sc->stats.chain_exit_auth_fail;
                                    } else {
                                        if (chain_mode >= 2u) {
                                            const uint32_t enc = next_slot + 1u;
                                            if (chain_mode >= 3u) {
                                                if (sc->chain_hint[slot] != enc) {
                                                    sc->chain_hint2[slot] = sc->chain_hint[slot];
                                                    sc->chain_hint[slot] = enc;
                                                }
                                            } else {
                                                sc->chain_hint[slot] = enc;
                                            }
                                            if (used_hint) ++sc->stats.chain_hint_hits;
                                            if (next_page != cur_page) ++sc->stats.chain_cross_page_hits;
                                        }
                                        if (rebound_inchain) ++sc->stats.chain_rebind_hits;
                                        sc->entry_hint[wafex_cir_jit_hint_idx(run->pc)] = next_slot + 1u;
                                        slot = next_slot;
                                        rec = next_rec;
                                        ++chain_steps;
                                        ++sc->stats.chain_hits;
                                        continue;
                                    }
                                }
                            }
                        }
                    }
                }
            }
            if (defer_run_sync && !skip_run_gpr_sync) wafex_cir_sync_run_from_frame(frame, run);
            *out_stop = WafexSlice;
            return WAFEX_CIR_STEP_EXECUTED;
        }
        if (cres.status == WAFEX_CIR_SIDECAR_STATUS_ROLLBACK_FAILED ||
            cres.committed_store != 0u) {
            if (defer_run_sync && !skip_run_gpr_sync && chain_steps > 0u) {
                wafex_cir_sync_run_from_frame(frame, run);
            }
            ++sc->stats.rollback_failed;
            *out_stop = WafexUnsupported;
            return WAFEX_CIR_STEP_FATAL;
        }
        if (chain_steps > 0u) {
            /* Earlier blocks already committed; leave next PC for outer dispatch. */
            if (defer_run_sync && !skip_run_gpr_sync) wafex_cir_sync_run_from_frame(frame, run);
            *out_stop = (run->irq && *run->irq) ? WafexInterrupted : WafexSlice;
            return WAFEX_CIR_STEP_EXECUTED;
        }
        break;
    }
    /* Zero-side-effect fallback: force pure-JIT retry (never livelock on CIR). */
    sc->force_jit_retry_valid = 1u;
    sc->force_jit_retry_asid = live_asid;
    sc->force_jit_retry_pc = run->pc;
    ++sc->stats.fallback_jit;
    return WAFEX_CIR_STEP_FALLBACK_JIT;
}

static inline enum WafexCirStepResult WafexCirSidecarTryExec(
    struct WafexCirSidecar *sc,
    uint8_t *frame,
    size_t frame_size,
    struct WafexRun *run,
    const uint8_t *fetched_bytes,
    unsigned fetched_len,
    enum WafexStop *out_stop) {
    return WafexCirSidecarTryExecFast(
        sc, frame, frame_size, run, fetched_bytes, fetched_len,
        0ULL, 0u, out_stop, 0);
}

/* Called by SnapshotDispatch.c ONLY after hooks->install_block succeeds and
 * valid_block() passes. Ensures promoted_entries reflects real JIT install! */
static inline int WafexCirSidecarNoteJitInstalled(struct WafexCirSidecar *sc,
                                                  uint64_t pc) {
    if (!sc || !sc->enabled) return 0;
    uint64_t live_asid = 0ULL, live_gen = 0ULL, live_epoch = 0ULL;
    if (!sc->auth.sync_and_get_epoch ||
        !sc->auth.sync_and_get_epoch(sc->auth.ctx, &live_asid, &live_gen, &live_epoch) ||
        live_asid == 0ULL) {
        return 0;
    }
    sc->last_live_asid = live_asid;
    if (sc->force_jit_retry_valid && sc->force_jit_retry_pc == pc &&
        (sc->force_jit_retry_asid == 0ULL || sc->force_jit_retry_asid == live_asid)) {
        sc->force_jit_retry_valid = 0u;
        sc->force_jit_retry_asid = 0ULL;
        sc->force_jit_retry_pc = 0ULL;
    }
    if (!sc->pending_promote_valid || sc->pending_promote_pc != pc ||
        sc->pending_promote_asid != live_asid) {
        return 0;
    }
    const uint64_t p_asid = sc->pending_promote_asid;
    sc->pending_promote_valid = 0u;
    sc->pending_promote_asid = 0ULL;
    sc->pending_promote_pc = 0ULL;
    const uint32_t slot = wafex_cir_pc_hash_find(sc, p_asid, pc);
    if (slot != WAFEX_CIR_SIDECAR_SLOT_NONE &&
        sc->records[slot].valid &&
        sc->records[slot].pfn0 != 0ULL &&
        !sc->records[slot].promoted) {
        sc->records[slot].promoted = 1u;
        sc->records[slot].clock_ref = 1u;
        ++sc->stats.promoted_entries;
        return 1;
    }
    return 0;
}

#ifdef __cplusplus
}
#endif
