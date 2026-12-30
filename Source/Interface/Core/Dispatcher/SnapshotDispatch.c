// SPDX-License-Identifier: MIT
// Single-vCPU external scheduler for executable snapshots.
// Mirrors the materialized exit protocol of RunDispatchLoop without HLE.
#include "ExternalDispatchBridge.h"
#include "ExternalGuestIsa.h"
#include "SnapshotFrame.h"
#if defined(WAFEX_EXPERIMENTAL_CIR_SIDECAR) && WAFEX_EXPERIMENTAL_CIR_SIDECAR
#include "WafexCirSidecar.h"
#endif

_Static_assert(WAFEX_SNAPSHOT_DISPATCH_EXTENDED_SIZE == SnapshotExtendedSize,
               "SnapshotExtendedSize macro mismatch");
_Static_assert(SnapshotAvxHigh == 192u && (SnapshotAvxHigh & 63u) == 0u,
               "SnapshotAvxHigh must match 64B-aligned CoreState::avx_high offset 192");
_Static_assert(SnapshotXcr0 == 4152u && SnapshotXcr0 + 8u == SnapshotFrameSize,
               "SnapshotXcr0 must sit in the 8-byte slot at frame offset 4152");
_Static_assert(offsetof(struct WafexSnapshotDispatchInstance, state) == 0,
               "WafexSnapshotDispatchInstance::inst->state must be at offset 0");
_Static_assert(WAFEX_SNAPSHOT_DISPATCH_MAX_GUEST_BYTES ==
                   WAFEX_PERSISTENT_MAX_GUEST_BYTES,
               "guest inst->snapshot buffer macro mismatch");
_Static_assert(WAFEX_SNAPSHOT_DISPATCH_WASM_BUFFER_SIZE ==
                   WAFEX_PERSISTENT_WASM_BUFFER_SIZE,
               "wasm buffer macro mismatch");

#ifndef WAFEX_DISPATCH_NO_LEGACY_GLOBAL
// Retained solely for backward-compatible single-vCPU entry points.
// SMP builds pass -DWAFEX_DISPATCH_NO_LEGACY_GLOBAL for .data=0 / .bss=0.
static struct WafexSnapshotDispatchInstance DefaultInstance;
#endif

static void store32(struct WafexSnapshotDispatchInstance *inst,
                    unsigned offset, uint32_t word) {
    __builtin_memcpy(inst->state + offset, &word, sizeof word);
}
static uint16_t load16(const struct WafexSnapshotDispatchInstance *inst,
                       unsigned offset) {
    uint16_t word;
    __builtin_memcpy(&word, inst->state + offset, sizeof word);
    return word;
}
static uint32_t load32(const struct WafexSnapshotDispatchInstance *inst,
                       unsigned offset) {
    uint32_t word;
    __builtin_memcpy(&word, inst->state + offset, sizeof word);
    return word;
}

static void store64_u(struct WafexSnapshotDispatchInstance *inst,
                      unsigned offset, uint64_t word) {
    __builtin_memcpy(inst->state + offset, &word, sizeof word);
}
static uint64_t load64_u(const struct WafexSnapshotDispatchInstance *inst,
                         unsigned offset) {
    uint64_t word;
    __builtin_memcpy(&word, inst->state + offset, sizeof word);
    return word;
}

static void enter_x87(struct WafexSnapshotDispatchInstance *inst, const struct WafexX87 *x) {
    __builtin_memcpy(inst->state + SnapshotMM, x->st, 8 * sizeof *x->st);
    __builtin_memcpy(inst->state + SnapshotFCW, &x->control, 2);
    __builtin_memcpy(inst->state + SnapshotFIP, &x->instruction_pointer, 8);
    const unsigned tag = x->tag;
    unsigned ftw = 0;
    for (unsigned i = 0; i < 8; ++i)
        if (((tag >> (2 * i)) & 3u) != 3u) ftw |= 1u << i;
    inst->state[SnapshotFTW] = (uint8_t)ftw;
    const uint32_t xs = x->status;
    const uint64_t lo =
        ((uint64_t)(xs & 1u)) | ((uint64_t)((xs >> 1) & 1u) << 8) |
        ((uint64_t)((xs >> 2) & 1u) << 16) | ((uint64_t)((xs >> 3) & 1u) << 24) |
        ((uint64_t)((xs >> 4) & 1u) << 32) | ((uint64_t)((xs >> 5) & 1u) << 40) |
        ((uint64_t)((xs >> 6) & 1u) << 48) | ((uint64_t)((xs >> 7) & 1u) << 56);
    const uint64_t hi =
        ((uint64_t)((xs >> 8) & 1u)) | ((uint64_t)((xs >> 9) & 1u) << 8) |
        ((uint64_t)((xs >> 10) & 1u) << 16) | ((uint64_t)((xs >> 11) & 7u) << 24) |
        ((uint64_t)((xs >> 14) & 1u) << 48) | ((uint64_t)((xs >> 15) & 1u) << 56);
    store64_u(inst, SnapshotX87Flags, lo);
    store64_u(inst, SnapshotX87Flags + 8, hi);
}

static void leave_x87(const struct WafexSnapshotDispatchInstance *inst, struct WafexX87 *x) {
    __builtin_memcpy(x->st, inst->state + SnapshotMM, 8 * sizeof *x->st);
    __builtin_memcpy(&x->control, inst->state + SnapshotFCW, 2);
    __builtin_memcpy(&x->instruction_pointer, inst->state + SnapshotFIP, 8);
    const uint64_t lo = load64_u(inst, SnapshotX87Flags);
    const uint64_t hi = load64_u(inst, SnapshotX87Flags + 8);
    const uint64_t b_lo = lo & 0x0101010101010101ULL;
    const uint64_t b_hi = hi & 0x0101000007010101ULL;
    x->status = (uint16_t)(
        ((b_lo >> 0) & 1u) | ((b_lo >> 7) & 2u) | ((b_lo >> 14) & 4u) |
        ((b_lo >> 21) & 8u) | ((b_lo >> 28) & 16u) | ((b_lo >> 35) & 32u) |
        ((b_lo >> 42) & 64u) | ((b_lo >> 49) & 128u) |
        (((b_hi >> 0) & 1u) << 8) | (((b_hi >> 8) & 1u) << 9) |
        (((b_hi >> 16) & 1u) << 10) | (((b_hi >> 24) & 7u) << 11) |
        (((b_hi >> 48) & 1u) << 14) | (((b_hi >> 56) & 1u) << 15));
    // FEX stores only occupied bits. Recover the full tag from each
    // physical 80-bit value, ignoring the sign and padding.
    const unsigned ftw = inst->state[SnapshotFTW];
    unsigned out_tag = 0xffffu;
    if (ftw) {
        out_tag = 0;
        for (unsigned i = 0; i < 8; ++i) {
            unsigned tag = 3;
            if (ftw & (1u << i)) {
                uint64_t significand = x->st[i][0];
                unsigned exponent = x->st[i][1] & 0x7fff;
                if (!exponent && !significand) tag = 1;
                else if (!exponent || exponent == 0x7fff || !(significand >> 63)) tag = 2;
                else tag = 0;
            }
            out_tag |= tag << (2 * i);
        }
    }
    x->tag = (uint16_t)out_tag;
}

// FEX CPUState uses inverted carry, deferred parity/auxiliary bits and
// direction as +1/-1. Match ContextImpl::SetFlagsFromCompactedEFLAGS.
static void enter(struct WafexSnapshotDispatchInstance *inst, const struct WafexRun *run,
                  int warm_state) {
    if (!warm_state) {
        __builtin_memset(inst->state, 0, sizeof inst->state);
    } else {
        // C3-w88: Targeted zero of non-architectural control/fault slots only
        // (avoids 4,192 B memory.fill on every warm WafexDispatchPersistentInstance).
        // Architectural regs (GPR/XMM/AvxHigh/MM/RIP/Flags/X87/Fs/Gs/Mxcsr) and
        // ExitFunctionLinker/L2Pointer/MonoBackpatcherWrite are overwritten below.
        __builtin_memset(inst->state, 0, 16u);
        __builtin_memset(inst->state + SnapshotFaultFlag, 0, 16u);
        __builtin_memset(inst->state + SnapshotBudget, 0,
                         WAFEX_SNAPSHOT_DISPATCH_EXTENDED_SIZE - SnapshotBudget);
    }
    enter_x87(inst, &run->x87);
    __builtin_memcpy(inst->state + SnapshotRip, &run->pc, 8);
    __builtin_memcpy(inst->state + SnapshotGpr, run->gpr, 16 * 8);
    __builtin_memcpy(inst->state + SnapshotXmm, run->xmm, 16 * sizeof *run->xmm);
    __builtin_memcpy(inst->state + SnapshotFsBase, &run->fs_base, 8);
    __builtin_memcpy(inst->state + SnapshotGsBase, &run->gs_base, 8);
    // WasmFPControl stays invalid after memset. The JIT reconstructs its
    // private rounding control lazily from the restored architectural MXCSR.
    store32(inst, SnapshotMxcsr, run->mxcsr);
    const uint32_t f = (uint32_t)run->flags;
    const uint64_t f0 =
        ((uint64_t)(f & 1u)) | ((uint64_t)((f >> 1) & 1u) << 8) |
        ((uint64_t)((f >> 2) & 1u) << 16) | ((uint64_t)((f >> 3) & 1u) << 24) |
        ((uint64_t)((f >> 4) & 1u) << 32) | ((uint64_t)((f >> 5) & 1u) << 40) |
        ((uint64_t)((f >> 6) & 1u) << 48) | ((uint64_t)((f >> 7) & 1u) << 56);
    const uint64_t f1 =
        ((uint64_t)((f >> 8) & 1u)) | ((uint64_t)((f >> 9) & 1u) << 8) |
        ((uint64_t)((f & 1024u) ? 255u : 1u) << 16) | ((uint64_t)((f >> 11) & 1u) << 24) |
        ((uint64_t)((f >> 12) & 1u) << 32) | ((uint64_t)((f >> 13) & 1u) << 40) |
        ((uint64_t)((f >> 14) & 1u) << 48) | ((uint64_t)((f >> 15) & 1u) << 56);
    const uint64_t f2 =
        ((uint64_t)((f >> 16) & 1u)) | ((uint64_t)((f >> 17) & 1u) << 8) |
        ((uint64_t)((f >> 18) & 1u) << 16) | ((uint64_t)((f >> 19) & 1u) << 24) |
        ((uint64_t)((f >> 20) & 1u) << 32) | ((uint64_t)((f >> 21) & 1u) << 40);
    store64_u(inst, SnapshotFlags, f0);
    store64_u(inst, SnapshotFlags + 8, f1);
    store64_u(inst, SnapshotFlags + 16, f2);
    store32(inst, SnapshotParity, !(f & 4));
    store32(inst, SnapshotAux, f & 16);
    store32(inst, SnapshotFlags + 24, ((f & 128) << 24) | ((f & 64) << 24) |
            (((f ^ 1) & 1) << 29) | ((f & 2048) << 17));
}

static uint64_t flags(const struct WafexSnapshotDispatchInstance *inst) {
    uint32_t nzcv = load32(inst, SnapshotFlags + 24);
    uint32_t pf = load32(inst, SnapshotParity) & 255;
    uint32_t f = ((nzcv >> 24) & 192) | (((nzcv >> 29) ^ 1) & 1) |
                 ((nzcv >> 17) & 2048) | ((pf ^ load32(inst, SnapshotAux)) & 16) |
                 ((uint32_t)__builtin_parity(pf ^ 1) << 2);
    // Keep only non-0xcd5 bits (0x3ff32a): bytes {1,3,5,8,9,12..21} + DF sign at byte 10.
    const uint64_t w0 = load64_u(inst, SnapshotFlags) & 0x0000010001000100ULL;
    const uint64_t w1 = load64_u(inst, SnapshotFlags + 8);
    const uint64_t w1m = w1 & 0x0101010100000101ULL;
    const uint64_t w2 = load64_u(inst, SnapshotFlags + 16) & 0x0000010101010101ULL;
    f |= (uint32_t)(((w0 >> 8) & 1u) << 1) | (uint32_t)(((w0 >> 24) & 1u) << 3) |
         (uint32_t)(((w0 >> 40) & 1u) << 5) |
         (uint32_t)((w1m & 1u) << 8) | (uint32_t)(((w1m >> 8) & 1u) << 9) |
         (uint32_t)(((w1 >> 23) & 1u) << 10) |
         (uint32_t)(((w1m >> 32) & 1u) << 12) | (uint32_t)(((w1m >> 40) & 1u) << 13) |
         (uint32_t)(((w1m >> 48) & 1u) << 14) | (uint32_t)(((w1m >> 56) & 1u) << 15) |
         (uint32_t)((w2 & 1u) << 16) | (uint32_t)(((w2 >> 8) & 1u) << 17) |
         (uint32_t)(((w2 >> 16) & 1u) << 18) | (uint32_t)(((w2 >> 24) & 1u) << 19) |
         (uint32_t)(((w2 >> 32) & 1u) << 20) | (uint32_t)(((w2 >> 40) & 1u) << 21);
    return f;
}

static unsigned fetch_page(struct WafexRun *run, uint64_t va, unsigned capacity,
                           unsigned *limit, unsigned *writable,
                           const unsigned char **out_src) {
    struct WafexPage code = run->resolve(run->opaque, va, WafexExecute, run->pc, 0);
    if (!code.base) {
        run->fault_address = va;
        run->fault_access = WafexExecute;
        run->fault_present = code.present;
        return 0;
    }
    if ((uintptr_t)code.base & 4095) __builtin_trap();
    if (code.writable) *limit = 1;
    if (writable) *writable |= code.writable != 0;
    unsigned offset = va & 4095;
    unsigned n = 4096 - offset;
    if (n > capacity) n = capacity;
    *out_src = (const unsigned char *)code.base + offset;
    return n;
}

static unsigned fetch(struct WafexRun *run, uint64_t va, unsigned char *out, unsigned capacity,
                      unsigned *limit, unsigned *writable) {
    const unsigned char *src = 0;
    unsigned n = fetch_page(run, va, capacity, limit, writable, &src);
    if (n) __builtin_memcpy(out, src, n);
    return n;
}



static unsigned tail_cache_index(uint64_t pc) {
    const unsigned shift = 64u - (unsigned)__builtin_ctz(WAFEX_RESOLVED_TAIL_CACHE_SIZE);
    return (unsigned)((pc * UINT64_C(0x9e3779b97f4a7c15)) >> shift);
}

static void clear_resolved_tail_cache(
    struct WafexSnapshotDispatchInstance *inst) {
    inst->last_tail_cache_epoch = 0;
    if (!inst->active_tail_cache) return;
    __builtin_memset(inst->active_tail_cache, 0,
                     sizeof *inst->active_tail_cache);
}

static unsigned inline_wasm_tail_cache_set_index(uint64_t pc) {
    return (unsigned)(((pc * WAFEX_INLINE_WASM_TAIL_CACHE_HASH_MUL) >> 49) &
                      (WAFEX_INLINE_WASM_TAIL_CACHE_SETS - 1u));
}

static void store64(struct WafexSnapshotDispatchInstance *inst,
                    unsigned offset, uint64_t word) {
    store64_u(inst, offset, word);
}

static void unbind_inline_wasm_tail_cache_frame(
    struct WafexSnapshotDispatchInstance *inst) {
    store64(inst, WAFEX_INLINE_WASM_TAIL_CACHE_FRAME_L2_OFFSET, 0);
    store64(inst, WAFEX_INLINE_WASM_TAIL_CACHE_FRAME_EPOCH_OFFSET, 0);
    inst->active_inline_tail_epoch = 0;
}

static void wipe_inline_wasm_tail_cache(
    struct WafexSnapshotDispatchInstance *inst) {
    struct WafexInlineWasmTailCache *iwc = inst->active_inline_wasm_tail_cache;
    unbind_inline_wasm_tail_cache_frame(inst);
    if (!iwc) return;
    __builtin_memset(iwc, 0, sizeof *iwc);
}

static void sync_inline_wasm_tail_cache(
    struct WafexSnapshotDispatchInstance *inst,
    const struct WafexPersistentDispatchHooks *hooks,
    uint64_t epoch) {
    struct WafexInlineWasmTailCache *iwc = inst->active_inline_wasm_tail_cache;
    if (!iwc) return;
    const void *cur_opaque = hooks ? hooks->opaque : 0;
    if (!hooks || epoch == 0 || epoch == UINT64_MAX || (uint32_t)epoch == 0 ||
        iwc != inst->last_inline_wasm_tail_cache_ptr ||
        cur_opaque != inst->last_inline_wasm_tail_cache_opaque ||
        (epoch >> 32) != (iwc->local_epoch >> 32)) {
        wipe_inline_wasm_tail_cache(inst);
        inst->last_inline_wasm_tail_cache_ptr = iwc;
        inst->last_inline_wasm_tail_cache_opaque = cur_opaque;
    }
    if (epoch != 0 && epoch != UINT64_MAX && (uint32_t)epoch != 0) {
        if (iwc->local_epoch != epoch) {
            iwc->byte_mask = (uint64_t)(WAFEX_INLINE_WASM_TAIL_CACHE_SETS - 1u) << 5;
            iwc->local_epoch = epoch;
        }
    } else {
        iwc->byte_mask = (uint64_t)(WAFEX_INLINE_WASM_TAIL_CACHE_SETS - 1u) << 5;
        iwc->local_epoch = 0;
    }
}

static void inline_wasm_tail_cache_insert(
    struct WafexSnapshotDispatchInstance *inst,
    uint64_t pc, uint64_t table_slot, uint64_t epoch) {
    struct WafexInlineWasmTailCache *iwc = inst->active_inline_wasm_tail_cache;
    if (!iwc || epoch == 0 || epoch == UINT64_MAX || (uint32_t)epoch == 0 ||
        table_slot == 0 || table_slot > 0xffffffffULL ||
        iwc->local_epoch != epoch)
        return;
    struct WafexInlineWasmTailCacheEntry *set =
        &iwc->entries[inline_wasm_tail_cache_set_index(pc) *
                      WAFEX_INLINE_WASM_TAIL_CACHE_WAYS];
    const struct WafexInlineWasmTailCacheEntry entry = {
        .guest_rip = pc,
        .slot = (uint32_t)table_slot,
        .epoch = (uint32_t)epoch,
    };
    if (set[0].guest_rip != pc && set[0].epoch == (uint32_t)epoch) {
        set[1] = set[0];
    }
    set[0] = entry;
}

static void bind_inline_wasm_tail_cache_frame(
    struct WafexSnapshotDispatchInstance *inst,
    uint64_t epoch) {
    struct WafexInlineWasmTailCache *iwc = inst->active_inline_wasm_tail_cache;
    if (!iwc || epoch == 0 || epoch == UINT64_MAX || (uint32_t)epoch == 0 ||
        iwc->local_epoch != epoch) {
        unbind_inline_wasm_tail_cache_frame(inst);
        return;
    }
    const uint64_t *ep_ptr = inst->active_inline_tail_epoch_ptr;
    if (!ep_ptr) {
        inst->active_inline_tail_epoch = epoch;
        ep_ptr = &inst->active_inline_tail_epoch;
    }
    store64(inst, WAFEX_INLINE_WASM_TAIL_CACHE_FRAME_L2_OFFSET,
            (uint64_t)(uintptr_t)iwc);
    store64(inst, WAFEX_INLINE_WASM_TAIL_CACHE_FRAME_EPOCH_OFFSET,
            (uint64_t)(uintptr_t)ep_ptr);
}

static int has_tail_source_hooks(
    const struct WafexPersistentDispatchHooks *hooks) {
    return hooks &&
           hooks->struct_size >= WAFEX_PERSISTENT_DISPATCH_HOOKS_TAIL_SOURCE_SIZE &&
           hooks->bind_tail_source && hooks->clear_tail_source;
}

static struct WafexPersistentDispatchStats *extended_stats(
    const struct WafexPersistentDispatchHooks *hooks) {
    if (!hooks || !hooks->stats ||
        hooks->struct_size < WAFEX_PERSISTENT_DISPATCH_HOOKS_STATS_SIZE ||
        hooks->stats_size < WAFEX_PERSISTENT_DISPATCH_STATS_MODE3_SIZE)
        return 0;
    return hooks->stats;
}

static uint64_t tail_resolve_miss(
    const struct WafexPersistentDispatchHooks *hooks) {
    struct WafexPersistentDispatchStats *stats = extended_stats(hooks);
    if (stats) ++stats->tail_resolve_misses;
    return 0;
}

static int consume_zero_progress_retry(unsigned *retries) {
    if (*retries >= WAFEX_PERSISTENT_ZERO_PROGRESS_RETRY_LIMIT - 1u) return 0;
    ++*retries;
    return 1;
}

static void clear_active_tail_source(
    struct WafexSnapshotDispatchInstance *inst,
    const struct WafexPersistentDispatchHooks *hooks) {
    if (!inst->active_tail_source_bound) return;
    hooks->clear_tail_source(hooks->opaque);
    inst->active_tail_source_bound = 0;
}

static int flush_data_cache(
    const struct WafexPersistentDispatchHooks *hooks,
    unsigned *need_flush);

static int synchronize(const struct WafexPersistentDispatchHooks *hooks,
                       uint64_t *epoch, unsigned *need_flush) {
    if (!hooks) return 1;
    if (hooks->stats) ++hooks->stats->invalidation_drains;
    uint32_t flags = 0;
    uint64_t next = 0;
    if (!hooks->sync_invalidation(hooks->opaque, &next, &flags) ||
        (flags & ~WafexPersistentNeedDataCacheFlush)) return 0;
    if (flags & WafexPersistentNeedDataCacheFlush) {
        if (!flush_data_cache(hooks, need_flush)) return 0;
    }
    *epoch = next;
    return 1;
}

static int valid_block(WafexSnapshotBlock fn, unsigned count, unsigned limit) {
    return fn && count && count <= limit;
}

static int prepare_block(
    const struct WafexPersistentDispatchHooks *hooks, uint64_t pc,
    unsigned source_length, unsigned decoded_count, unsigned writable) {
    return hooks->prepare_block(hooks->opaque, pc, source_length,
                                decoded_count, writable);
}

static int has_branch_page_hooks(
    const struct WafexPersistentDispatchHooks *hooks) {
    return hooks &&
           hooks->struct_size >= WAFEX_PERSISTENT_DISPATCH_HOOKS_BRANCH_PAGE_SIZE &&
           hooks->get_requested_branch_page &&
           hooks->compile_snapshot_2page &&
           hooks->prepare_block_2page;
}

static int branch_page_delta_valid(uint64_t p0, uint64_t p1) {
    if ((p0 & 4095ull) != 0u || (p1 & 4095ull) != 0u || p0 == p1) return 0;
    uint64_t diff = (p1 > p0) ? (p1 - p0) : (p0 - p1);
    return (diff / 4096ull) <= 0x7fffffull;
}

// Handles WafexSnapshotCompileNeedBranchPage (status == 5) without growing
// dispatch()'s stack frame or WafexSnapshotDispatchInstance: stages page 2 in
// the disjoint tail 4 KiB of inst->compiled_wasm (wasm_cap = 61,440 B > 50 KB).
// Probes run->resolve() directly so an unmapped/NX/writable branch target
// never mutates run->fault_* or raises a spurious #PF; falls back silently to
// page-1-only compilation (flags = 0).
__attribute__((noinline))
static int inline_epoch_is_clean(
    const struct WafexSnapshotDispatchInstance *inst,
    const struct WafexRun *run, uint64_t expected_epoch);

static int handle_need_branch_page(
    struct WafexSnapshotDispatchInstance *inst,
    struct WafexRun *run,
    const struct WafexPersistentDispatchHooks *hooks,
    uint64_t pc,
    unsigned n,
    unsigned limit,
    unsigned bypass,
    unsigned *decoded_count,
    uint64_t *epoch,
    unsigned *need_flush,
    unsigned *force_bypass_next,
    unsigned *zero_progress_retries,
    uint64_t *out_used_page2,
    unsigned *out_retry_outer,
    unsigned *out_abort_dispatch,
    enum WafexStop *out_stop) {
    _Static_assert(sizeof(inst->compiled_wasm) >= 8192u,
                   "compiled_wasm too small for disjoint 4 KiB branch-page buffer");
    *out_used_page2 = 0u;
    if (hooks->stats) ++hooks->stats->need_pages;
    if (!has_branch_page_hooks(hooks)) {
        return WafexSnapshotCompileError;
    }
    const unsigned wasm_cap = (unsigned)(sizeof inst->compiled_wasm - 4096u);
    const uint64_t p0 = pc & ~4095ull;
    const uint64_t page2_base =
        bypass ? 0u : hooks->get_requested_branch_page(hooks->opaque);
    if (!bypass && branch_page_delta_valid(p0, page2_base)) {
        // Direct read-only probe: NEVER call fetch_page() here because
        // fetch_page() mutates run->fault_address/access/present on denial.
        struct WafexPage p2 =
            run->resolve(run->opaque, page2_base, WafexExecute, pc, 0);
        if (p2.base && !p2.writable && !((uintptr_t)p2.base & 4095u)) {
            unsigned char *page2_buf = inst->compiled_wasm + wasm_cap;
            __builtin_memcpy(page2_buf, p2.base, 4096u);
            uint64_t after_p2 = *epoch;
            // C3-w236: Skip redundant synchronize() when inline_epoch_flags proves clean epoch & no flush/IRQ.
            if (!inline_epoch_is_clean(inst, run, *epoch) &&
                !synchronize(hooks, &after_p2, need_flush)) {
                *out_stop = WafexUnsupported;
                *out_abort_dispatch = 1u;
                return WafexSnapshotCompileError;
            }
            if (*need_flush) *force_bypass_next = 1u;
            if (after_p2 != *epoch) {
                *epoch = after_p2;
                inst->active_epoch = *epoch;
                if (!consume_zero_progress_retry(zero_progress_retries)) {
                    *out_stop = WafexSlice;
                    *out_abort_dispatch = 1u;
                } else {
                    *out_retry_outer = 1u;
                }
                return WafexSnapshotCompileError;
            }
            if (!*force_bypass_next && !*need_flush) {
                *decoded_count = 0u;
                int c2 = hooks->compile_snapshot_2page(
                    hooks->opaque, pc, inst->snapshot, n,
                    page2_base, page2_buf, 4096u,
                    decoded_count, inst->compiled_wasm, wasm_cap,
                    limit, WAFEX_SNAPSHOT_FLAG_BRANCH_PAGE);
                if (c2 > 0 && c2 != WafexSnapshotCompileNeedBranchPage &&
                    (unsigned)c2 <= wasm_cap &&
                    *decoded_count > 0u && *decoded_count <= limit) {
                    *out_used_page2 = page2_base;
                    return c2;
                }
            }
        }
    }
    // Silent fallback: compile page 1 only (without WAFEX_SNAPSHOT_FLAG_BRANCH_PAGE).
    *decoded_count = 0u;
    int c1 = hooks->compile_snapshot_2page(
        hooks->opaque, pc, inst->snapshot, n,
        0u, 0, 0u,
        decoded_count, inst->compiled_wasm, sizeof inst->compiled_wasm,
        limit, 0u);
    if (c1 == WafexSnapshotCompileNeedBranchPage) {
        return WafexSnapshotCompileError;
    }
    return c1;
}

static int flush_data_cache(
    const struct WafexPersistentDispatchHooks *hooks,
    unsigned *need_flush) {
    if (!hooks->on_data_cache_flush) return 0;
    hooks->on_data_cache_flush(hooks->opaque);
    if (hooks->stats) ++hooks->stats->order_b_flushes;
    if (need_flush) *need_flush = 1;
    return 1;
}

static int inline_epoch_is_clean(
    const struct WafexSnapshotDispatchInstance *inst,
    const struct WafexRun *run, uint64_t expected_epoch) {
    return inst->active_inline_epoch_flags && expected_epoch != 0 &&
           __atomic_load_n(inst->active_inline_epoch_flags, __ATOMIC_ACQUIRE) ==
               (expected_epoch << 1) &&
           !(run->irq && *run->irq);
}

__attribute__((noinline))
static uint64_t resolve_external_tail_fail(
    struct WafexSnapshotDispatchInstance *inst,
    const struct WafexPersistentDispatchHooks *hooks,
    int clear_cache_and_source) {
    if (clear_cache_and_source) {
        clear_resolved_tail_cache(inst);
        wipe_inline_wasm_tail_cache(inst);
        hooks->clear_tail_source(hooks->opaque);
        inst->active_tail_source_bound = 0;
    }
    return tail_resolve_miss(hooks);
}

__attribute__((noinline))
static uint64_t resolve_external_tail_slow(
    struct WafexSnapshotDispatchInstance *inst,
    const struct WafexPersistentDispatchHooks *hooks,
    struct WafexRun *run,
    struct WafexPersistentDispatchStats *stats,
    uint32_t chaining_mode,
    unsigned lookup_limit,
    int inline_clean,
    uint64_t pc) {
    const int direct_multiblock = chaining_mode == 3u;
    unsigned need_flush = 0;
    if (!inline_clean) {
        if (!synchronize(hooks, &inst->active_epoch, &need_flush) ||
            (run->irq && *run->irq))
            return tail_resolve_miss(hooks);
        if (need_flush) {
            inst->active_force_bypass = 1;
            return tail_resolve_miss(hooks);
        }
    }
    const uint64_t epoch_before = inst->active_epoch;

    // On slow-path synchronize() (e.g. v3 without inline_epoch_flags), check
    // the epoch-keyed tail target cache before invoking prepare/lookup.
    struct WafexResolvedTailCache *tail_cache = inst->active_tail_cache;
    if (tail_cache && !inline_clean) {
        const struct WafexResolvedTailEntry *hit = 0;
        if (tail_cache->mru0.epoch == epoch_before &&
            tail_cache->mru0.pc == pc &&
            tail_cache->mru0.mode == chaining_mode) {
            hit = &tail_cache->mru0;
        } else if (tail_cache->mru1.epoch == epoch_before &&
                   tail_cache->mru1.pc == pc &&
                   tail_cache->mru1.mode == chaining_mode) {
            hit = &tail_cache->mru1;
        } else {
            const struct WafexResolvedTailEntry *cand =
                &tail_cache->entries[tail_cache_index(pc)];
            if (cand->epoch == epoch_before && cand->pc == pc &&
                cand->mode == chaining_mode)
                hit = cand;
        }
        if (hit && hit->count && hit->count <= lookup_limit &&
            hit->table_slot && hit->table_slot <= 0xffffffffULL) {
            const uint64_t hit_handle = hit->handle;
            const uint64_t hit_slot = hit->table_slot;
            const uint32_t hit_count = hit->count;
            if (hit != &tail_cache->mru0) {
                tail_cache->mru1 = tail_cache->mru0;
                tail_cache->mru0 = (struct WafexResolvedTailEntry){
                    .epoch = epoch_before, .pc = pc, .handle = hit_handle,
                    .table_slot = hit_slot, .count = hit_count,
                    .mode = chaining_mode,
                };
            }
            if (!hooks->bind_tail_source(hooks->opaque, hit_handle, hit_slot,
                                         WAFEX_PERSISTENT_DIRECT_CHAIN_EXIT_SLOT)) {
                clear_resolved_tail_cache(inst);
                hooks->clear_tail_source(hooks->opaque);
                inst->active_tail_source_bound = 0;
                return tail_resolve_miss(hooks);
            }
            inst->active_tail_source_bound = 1;
            if (run->irq && *run->irq) {
                clear_active_tail_source(inst, hooks);
                return tail_resolve_miss(hooks);
            }
            if (hooks->stats) ++hooks->stats->cache_hits;
            inline_wasm_tail_cache_insert(inst, pc, hit_slot, epoch_before);
            if (stats) {
                ++stats->tail_resolve_hits;
                ++stats->direct_tail_hits;
            }
            ++inst->active_tail_transitions;
            return hit_slot;
        }
    }

    uint64_t handle = 0, table_slot = 0;
    WafexSnapshotBlock fn = 0;
    unsigned count = 0, writable = 0;
    if (!prepare_block(hooks, pc, 1, 0, 0)) return tail_resolve_miss(hooks);
    int lookup = hooks->lookup_block(hooks->opaque, pc, lookup_limit, &handle,
                                     &table_slot, &fn, &count, &writable);
    if (lookup != WafexPersistentBlockReady ||
        !valid_block(fn, count, lookup_limit) ||
        (!direct_multiblock && count != 1) || writable || !table_slot ||
        table_slot > 0xffffffffULL) {
        if (lookup == WafexPersistentBlockMiss ||
            lookup == WafexPersistentBlockReady) {
            if (hooks->stats) ++hooks->stats->cache_misses;
        }
        return tail_resolve_miss(hooks);
    }
    if (hooks->stats) ++hooks->stats->cache_hits;

    uint64_t epoch_after = epoch_before;
    if (!inline_epoch_is_clean(inst, run, epoch_before)) {
        if (!synchronize(hooks, &epoch_after, &need_flush))
            return tail_resolve_miss(hooks);
        if (need_flush) {
            inst->active_force_bypass = 1;
            return tail_resolve_miss(hooks);
        }
        if (epoch_after != epoch_before || (run->irq && *run->irq))
            return tail_resolve_miss(hooks);
    }
    inst->active_epoch = epoch_after;
    if (!hooks->bind_tail_source(hooks->opaque, handle, table_slot,
                                 WAFEX_PERSISTENT_DIRECT_CHAIN_EXIT_SLOT)) {
        clear_resolved_tail_cache(inst);
        hooks->clear_tail_source(hooks->opaque);
        inst->active_tail_source_bound = 0;
        return tail_resolve_miss(hooks);
    }
    inst->active_tail_source_bound = 1;
    hooks->cache_direct_target(hooks->opaque, pc, handle, table_slot,
                               epoch_before, epoch_after);
    uint64_t epoch_after_cache = epoch_after;
    if (!inline_epoch_is_clean(inst, run, epoch_after)) {
        if (!synchronize(hooks, &epoch_after_cache, &need_flush) || need_flush ||
            epoch_after_cache != epoch_after || (run->irq && *run->irq)) {
            if (need_flush) inst->active_force_bypass = 1;
            clear_resolved_tail_cache(inst);
            clear_active_tail_source(inst, hooks);
            return tail_resolve_miss(hooks);
        }
    }
    if (tail_cache && epoch_after != 0 && epoch_after != UINT64_MAX) {
        const struct WafexResolvedTailEntry entry = {
            .epoch = epoch_after, .pc = pc, .handle = handle,
            .table_slot = table_slot, .count = count, .mode = chaining_mode,
        };
        tail_cache->entries[tail_cache_index(pc)] = entry;
        tail_cache->mru1 = tail_cache->mru0;
        tail_cache->mru0 = entry;
    }
    inline_wasm_tail_cache_insert(inst, pc, table_slot, epoch_after);
    if (stats) {
        ++stats->tail_resolve_hits;
        ++stats->direct_tail_hits;
    }
    ++inst->active_tail_transitions;
    return table_slot;
}

uint64_t WafexResolveExternalTailTarget(uint64_t frame_address) {
    if (!frame_address || (frame_address & 63u)) return 0;
    struct WafexSnapshotDispatchInstance *inst =
        (struct WafexSnapshotDispatchInstance *)(uintptr_t)frame_address;
    const uint32_t chaining_mode = inst->active_tail_fast_mode;
    const unsigned budget = load32(inst, SnapshotBudget);
    const struct WafexPersistentDispatchHooks *hooks = inst->active_hooks;
    struct WafexRun *run = inst->active_run;
    if (!hooks || !run) return 0;
    if (!chaining_mode) {
        const uint32_t raw_mode = hooks->enable_direct_chaining & 3u;
        if (!(raw_mode & 1u)) return 0;
        struct WafexPersistentDispatchStats *st = extended_stats(hooks);
        if (st) ++st->tail_resolve_calls;
        return resolve_external_tail_fail(inst, hooks, 0);
    }
    struct WafexPersistentDispatchStats *stats =
        (struct WafexPersistentDispatchStats *)inst->active_tail_stats;
    if (stats) ++stats->tail_resolve_calls;
    uint64_t *const reasons = inst->active_tail_miss_reasons;
    const volatile uint32_t *irq = inst->active_irq;
    if (!inst->active_tail_source_bound || !budget || (irq && *irq)) {
        if (reasons) ++reasons[WafexTailMissBudgetZeroOrGate];
        return resolve_external_tail_fail(inst, hooks, 0);
    }

    const unsigned target_limit = inst->active_target_limit;
    const unsigned lookup_limit = budget < target_limit ? budget : target_limit;
    uint64_t pc = 0;
    __builtin_memcpy(&pc, inst->state + SnapshotRip, sizeof pc);

    // W37 zero-write direct-mapped fast path: eliminates mru0/mru1 double
    // probes and 80 B write-back thrash on RET / indirect JMP / computed-goto
    // dispatch rings; also populates opt-in W37b inline WasmTailCache.
    const uint64_t epoch = inst->active_epoch;
    const uint64_t *epoch_flags = inst->active_inline_epoch_flags;
    const int inline_clean =
        epoch_flags && epoch != 0 &&
        __atomic_load_n(epoch_flags, __ATOMIC_ACQUIRE) == (epoch << 1);
    struct WafexResolvedTailCache *tail_cache = inst->active_tail_cache;
    if (inline_clean && tail_cache) {
        const struct WafexResolvedTailEntry *hit =
            &tail_cache->entries[tail_cache_index(pc)];
        if (hit->pc == pc && hit->epoch == epoch && hit->mode == chaining_mode &&
            hit->count && hit->table_slot && hit->table_slot <= 0xffffffffULL) {
            if (hit->count > lookup_limit) {
                if (reasons) ++reasons[WafexTailMissLookupLimitExceeded];
                return resolve_external_tail_slow(inst, hooks, run, stats,
                                                  chaining_mode, lookup_limit,
                                                  inline_clean, pc);
            }
            if (reasons) ++reasons[WafexTailMissL2ConflictFastHit];
            WafexPersistentBindTailSourceFn bind_tail =
                (WafexPersistentBindTailSourceFn)inst->active_bind_tail_fn;
            if (!bind_tail(inst->active_opaque, hit->handle, hit->table_slot,
                           WAFEX_PERSISTENT_DIRECT_CHAIN_EXIT_SLOT))
                return resolve_external_tail_fail(inst, hooks, 1);
            inst->active_tail_source_bound = 1;
            if (irq && *irq) {
                clear_active_tail_source(inst, hooks);
                return resolve_external_tail_fail(inst, hooks, 0);
            }
            if (hooks->stats) ++hooks->stats->cache_hits;
            inline_wasm_tail_cache_insert(inst, pc, hit->table_slot, epoch);
            if (stats) {
                ++stats->tail_resolve_hits;
                ++stats->direct_tail_hits;
            }
            ++inst->active_tail_transitions;
            return hit->table_slot;
        }
    }

#if defined(WAFEX_EXPERIMENTAL_CIR_SIDECAR) && WAFEX_EXPERIMENTAL_CIR_SIDECAR
    // H3 W550: short-circuit guaranteed-miss tail resolves targeting a live,
    // non-promoted CIR3 block (99.986% miss rate on T=2048 ch=3) before
    // prepare_block() + lookup_block(). JIT priority stays intact on exit.
    if (inst->active_cir_sidecar && inst->active_cir_sidecar->enabled &&
        inst->active_cir_sidecar->chain_enabled >= 3u) {
        const struct WafexCirSidecar *cir_sc = inst->active_cir_sidecar;
        const uint32_t eh_idx = wafex_cir_jit_hint_idx(pc);
        const uint32_t eh = cir_sc->entry_hint[eh_idx];
        if (eh != 0u && eh <= WAFEX_CIR_SIDECAR_CAP) {
            const struct WafexCirSidecarRecord *er = &cir_sc->records[eh - 1u];
            const struct WafexCirJitHint *jh = &cir_sc->jit_hints[eh_idx];
            if (er->valid && !er->promoted &&
                er->asid == cir_sc->last_live_asid && er->pc == pc &&
                !(jh->asid == cir_sc->last_live_asid && jh->epoch == epoch &&
                  jh->pc == pc && jh->mode == chaining_mode && jh->fn)) {
                return tail_resolve_miss(hooks);
            }
        }
    }
#endif
    if (reasons) ++reasons[WafexTailMissSlowLookup];
    return resolve_external_tail_slow(inst, hooks, run, stats, chaining_mode,
                                      lookup_limit, inline_clean, pc);
}

static enum WafexStop dispatch(
    struct WafexSnapshotDispatchInstance *inst,
    struct WafexRun *run, const struct WafexPersistentDispatchHooks *hooks,
    const struct WafexSnapshotDispatchHooks *snapshot_hooks) {
    unsigned length = 0, count = 0;
    uint64_t pc = 0;
    WafexSnapshotBlock block = 0;
    uint64_t handle = 0, table_slot = 0;
    unsigned block_persistent = 0;
    unsigned zero_progress_retries = 0;
    enum WafexStop stop = WafexSlice;
    const uint32_t chaining_mode = hooks ? hooks->enable_direct_chaining & 3u : 0u;
    const int direct = (chaining_mode & 1u) != 0;
    const int multiblock_ok = (chaining_mode & 2u) != 0;
    const int direct_multiblock = direct && multiblock_ok;
    const int yield_budget_tail =
        hooks && (hooks->enable_direct_chaining &
                  WAFEX_PERSISTENT_CHAIN_YIELD_BUDGET_TAIL) != 0;
    uint64_t epoch = 0;
    unsigned direct_bound = 0;
    unsigned force_bypass_next = 0;
    unsigned budget_tail_single_steps = 0;
    unsigned prior_zp_in_slice = 0;
    uint64_t (*const avx_high)[2] =
        (snapshot_hooks &&
         snapshot_hooks->hooks_size >= WAFEX_SNAPSHOT_DISPATCH_AVX_HIGH_SIZE)
            ? snapshot_hooks->avx_high
            : 0;
    const uint64_t *const xcr0_ptr =
        (snapshot_hooks &&
         snapshot_hooks->hooks_size >= WAFEX_SNAPSHOT_DISPATCH_XCR0_SIZE)
            ? snapshot_hooks->xcr0_ptr
            : 0;
    const uint64_t retired_at_entry = run->retired;
    const int warm_state = hooks && inst->active_epoch != 0;
    enter(inst, run, warm_state);
    if (avx_high)
        __builtin_memcpy(inst->state + SnapshotAvxHigh, avx_high,
                         16 * sizeof *avx_high);
    if (xcr0_ptr) {
        const uint64_t xcr0 = *xcr0_ptr;
        __builtin_memcpy(inst->state + SnapshotXcr0, &xcr0, 8);
    }
    if (run->bind_memory) run->bind_memory(run, inst->state);
    store64(inst, WAFEX_SNAPSHOT_FRAME_EXIT_FUNCTION_LINKER_OFFSET,
            (uint64_t)(uintptr_t)run->irq);
    inst->active_hooks = hooks;
    inst->active_run = hooks ? run : 0;
    inst->active_force_bypass = 0;
    inst->active_tail_source_bound = 0;
    inst->active_tail_transitions = 0;
    inst->active_tail_fast_mode =
        (hooks && direct && has_tail_source_hooks(hooks)) ? (uint8_t)chaining_mode : 0u;
    inst->active_target_limit = chaining_mode == 3u ? 64u : 1u;
    inst->active_tail_stats = extended_stats(hooks);
    inst->active_irq = run->irq;
    inst->active_opaque = hooks ? hooks->opaque : 0;
    inst->active_bind_tail_fn =
        (hooks && has_tail_source_hooks(hooks)) ? (void *)hooks->bind_tail_source : 0;
    inst->active_tail_cache = (snapshot_hooks &&
                               snapshot_hooks->hooks_size >=
                                   WAFEX_SNAPSHOT_DISPATCH_TAIL_CACHE_SIZE)
                                  ? snapshot_hooks->tail_cache
                                  : 0;
    inst->active_inline_epoch_flags =
        (snapshot_hooks &&
         snapshot_hooks->hooks_size >=
             WAFEX_SNAPSHOT_DISPATCH_INLINE_EPOCH_SIZE)
            ? snapshot_hooks->inline_epoch_flags
            : 0;
    inst->active_inline_wasm_tail_cache =
        (snapshot_hooks &&
         snapshot_hooks->hooks_size >=
             WAFEX_SNAPSHOT_DISPATCH_INLINE_WASM_TAIL_CACHE_SIZE)
            ? snapshot_hooks->inline_wasm_tail_cache
            : 0;
    inst->active_inline_tail_epoch_ptr =
        (snapshot_hooks &&
         snapshot_hooks->hooks_size >=
             WAFEX_SNAPSHOT_DISPATCH_INLINE_TAIL_EPOCH_SIZE)
            ? snapshot_hooks->inline_tail_epoch_ptr
            : 0;
    inst->active_inline_tail_epoch = 0;
    inst->active_tail_miss_reasons =
        (snapshot_hooks &&
         snapshot_hooks->hooks_size >=
             WAFEX_SNAPSHOT_DISPATCH_TAIL_MISS_REASONS_SIZE)
            ? snapshot_hooks->tail_miss_reasons
            : 0;
#if defined(WAFEX_EXPERIMENTAL_CIR_SIDECAR) && WAFEX_EXPERIMENTAL_CIR_SIDECAR
    inst->active_cir_sidecar =
        (snapshot_hooks &&
         snapshot_hooks->hooks_size >=
             WAFEX_SNAPSHOT_DISPATCH_CIR_SIDECAR_SIZE)
            ? snapshot_hooks->cir_sidecar
            : 0;
#endif
    unsigned tail_cache_validated = 0;
    for (;;) {
        if (run->irq && *run->irq) { stop = WafexInterrupted; break; }
        unsigned need_flush = 0;
        if (hooks && !synchronize(hooks, &epoch, &need_flush)) {
            clear_resolved_tail_cache(inst);
            stop = WafexUnsupported;
            break;
        }
        if (need_flush) {
            force_bypass_next = 1;
            clear_resolved_tail_cache(inst);
            wipe_inline_wasm_tail_cache(inst);
            tail_cache_validated = 1;
        } else if (!tail_cache_validated && inst->active_tail_cache) {
            // Preserve all 64 epoch-stamped entries across benign syscalls.
            // Clear only on first init, pointer/opaque swap, epoch==0,
            // epoch==UINT64_MAX, or epoch wraparound.
            const void *cur_opaque = hooks ? hooks->opaque : 0;
            if (!hooks || !epoch || epoch == UINT64_MAX ||
                inst->active_tail_cache != inst->last_tail_cache_ptr ||
                cur_opaque != inst->last_tail_cache_opaque ||
                epoch < inst->last_tail_cache_epoch) {
                clear_resolved_tail_cache(inst);
            }
            inst->last_tail_cache_ptr = inst->active_tail_cache;
            inst->last_tail_cache_opaque = cur_opaque;
            inst->last_tail_cache_epoch = epoch;
            tail_cache_validated = 1;
        } else if (inst->active_tail_cache && hooks &&
                   (epoch == 0 || epoch == UINT64_MAX ||
                    epoch < inst->last_tail_cache_epoch)) {
            clear_resolved_tail_cache(inst);
            inst->last_tail_cache_ptr = inst->active_tail_cache;
            inst->last_tail_cache_opaque = hooks->opaque;
            inst->last_tail_cache_epoch = epoch;
        } else if (inst->active_tail_cache && hooks) {
            inst->last_tail_cache_epoch = epoch;
        }
        inst->active_epoch = epoch;
        if (direct && !direct_bound) {
            if (!hooks->bind_direct_chaining(hooks->opaque, inst->state, epoch)) {
                stop = WafexUnsupported;
                break;
            }
            direct_bound = 1;
        }
        if (!run->budget) break;
        // A inst->snapshot block may contain several guest instructions. Never
        // compile a block that cannot fit in the remaining Linux slice: the
        // old count > budget exit made no progress and could repeat forever.
        const unsigned max_limit = multiblock_ok ? 64u : 32u;
        if (yield_budget_tail && multiblock_ok &&
            run->retired > retired_at_entry && run->budget < max_limit)
            break;
        unsigned limit = (direct && !direct_multiblock) || force_bypass_next ||
                budget_tail_single_steps ? 1u :
            (run->budget < max_limit ? (unsigned)run->budget : max_limit);
        unsigned writable = 0;
        unsigned persistent_hit = 0;
        const unsigned snapshot_capacity = hooks ? WAFEX_PERSISTENT_MAX_GUEST_BYTES : 128u;
        const unsigned char *code_src = 0;
        unsigned n = hooks
            ? fetch_page(run, run->pc, snapshot_capacity, &limit, &writable, &code_src)
            : fetch(run, run->pc, inst->snapshot, snapshot_capacity, &limit, &writable);
        if (!n) { stop = WafexFetchFault; break; }

        uint64_t epoch_before = epoch;
        if (hooks && !inline_epoch_is_clean(inst, run, epoch)) {
            uint64_t after_fetch = epoch;
            if (!synchronize(hooks, &after_fetch, &need_flush)) {
                stop = WafexUnsupported;
                break;
            }
            if (need_flush) force_bypass_next = 1;
            if (after_fetch != epoch) {
                epoch = after_fetch;
                inst->active_epoch = epoch;
                if (!consume_zero_progress_retry(&zero_progress_retries)) {
                    stop = WafexSlice;
                    break;
                }
                continue;
            }
        }

        unsigned i = 0;
        if (!hooks && block && pc == run->pc && length == n && count <= limit)
            while (i < n && inst->previous[i] == inst->snapshot[i]) ++i;
        if (!hooks && i != n) {
            if (block) { run->release(); block = 0; }
            pc = run->pc;
            struct WafexInstallation result = {0};
            enum WafexInstallStatus status = run->install(pc, inst->snapshot, n, limit, &result);
            if (status == WafexNeedPage) {
                if (result.block || n >= 15 || ((pc + n) & 4095)) __builtin_trap();
                limit = 1;
                unsigned extra = fetch(run, pc + n, inst->snapshot + n, 15 - n, &limit, &writable);
                if (!extra) { stop = WafexFetchFault; break; }
                n += extra;
                status = run->install(pc, inst->snapshot, n, limit, &result);
            }
            block = result.block;
            count = result.count;
            if (status != WafexInstalled || !block || !count || count > limit) { stop = WafexUnsupported; break; }
            // A two-page inst->snapshot never matches the first-page length on a later hit.
            length = n;
            __builtin_memcpy(inst->previous, inst->snapshot, n);
            block_persistent = 0;
        } else if (hooks) {
            pc = run->pc;
            block = 0;
            handle = table_slot = 0;
            count = 0;
            block_persistent = 0;
            if (!prepare_block(hooks, pc, 1, 0, writable)) {
                stop = WafexUnsupported;
                break;
            }
            if (writable || need_flush || force_bypass_next || budget_tail_single_steps) limit = 1;
            int lookup = WafexPersistentBlockMiss;
            unsigned lookup_attempted = 0;
            if (!writable && !need_flush && !force_bypass_next && !budget_tail_single_steps) {
                lookup_attempted = 1;
                lookup = hooks->lookup_block(hooks->opaque, run->pc, limit,
                    &handle, &table_slot, &block, &count, &writable);
                if (lookup != WafexPersistentBlockMiss &&
                    lookup != WafexPersistentBlockReady) {
                    stop = WafexUnsupported;
                    break;
                }
            }
            if (lookup == WafexPersistentBlockReady &&
                (writable || !valid_block(block, count, limit))) {
                lookup = WafexPersistentBlockMiss;
                block = 0;
                handle = table_slot = 0;
                count = 0;
            }
            if (lookup == WafexPersistentBlockReady) {
                persistent_hit = 1;
                if (hooks->stats) ++hooks->stats->cache_hits;
            } else if (lookup_attempted && lookup == WafexPersistentBlockMiss) {
                if (hooks->stats) ++hooks->stats->cache_misses;
            }
            if (lookup == WafexPersistentBlockMiss) {
                if (code_src) __builtin_memcpy(inst->snapshot, code_src, n);
                block = 0;
                handle = table_slot = 0;
                count = 0;

                // The primary cache is scoped to the active address space.
                // Once bytes have been fetched with execute permission, C1
                // can compare the immutable inst->snapshot and PFN dependencies to
                // rebind an identical read-only block compiled in another
                // address space. The callback owns the PFN/code_gen checks;
                // the dispatcher still validates its returned function,
                // count, writability, and callable slot before execution.
                WafexSnapshotLookupBlockWithSnapshotFn snapshot_lookup = 0;
                if (snapshot_hooks &&
                    snapshot_hooks->hooks_size >=
                        WAFEX_SNAPSHOT_DISPATCH_LOOKUP_HOOKS_SIZE)
                    snapshot_lookup =
                        snapshot_hooks->lookup_block_with_snapshot;
                if (snapshot_lookup && !writable && !need_flush &&
                    !force_bypass_next && !budget_tail_single_steps) {
                    int snapshot_result = snapshot_lookup(
                        hooks->opaque, pc, inst->snapshot, n, limit, &handle,
                        &table_slot, &block, &count, &writable);
                    if (snapshot_result != WafexPersistentBlockMiss &&
                        snapshot_result != WafexPersistentBlockReady) {
                        stop = WafexUnsupported;
                        break;
                    }
                    if (snapshot_result == WafexPersistentBlockReady &&
                        (writable || !handle || !table_slot ||
                         table_slot > 0xffffffffULL ||
                         !valid_block(block, count, limit))) {
                        snapshot_result = WafexPersistentBlockMiss;
                        block = 0;
                        handle = table_slot = 0;
                        count = 0;
                    }
                    if (snapshot_result == WafexPersistentBlockReady) {
                        lookup = WafexPersistentBlockReady;
                        persistent_hit = 1;
                        block_persistent = 1;
                        if (hooks->stats) ++hooks->stats->cache_hits;
                        if (snapshot_hooks->hooks_size >=
                                WAFEX_SNAPSHOT_DISPATCH_REBIND_COUNTER_SIZE &&
                            snapshot_hooks->pfn_rebind_hits)
                            ++*snapshot_hooks->pfn_rebind_hits;
                    } else if (writable) {
                        // A page discovered writable by the adapter after the
                        // inst->snapshot fetch must take the existing transient,
                        // single-instruction path.
                        block = 0;
                        handle = table_slot = 0;
                        count = 0;
                        limit = 1;
                    } else {
                        // A miss cannot transfer a slot or function to the
                        // dispatcher, even if a callback partially filled its
                        // output parameters.
                        block = 0;
                        handle = table_slot = 0;
                        count = 0;
                    }
                }
                if (lookup != WafexPersistentBlockReady) {
#if defined(WAFEX_EXPERIMENTAL_CIR_SIDECAR) && WAFEX_EXPERIMENTAL_CIR_SIDECAR
                    if (snapshot_hooks &&
                        snapshot_hooks->hooks_size >= WAFEX_SNAPSHOT_DISPATCH_CIR_SIDECAR_SIZE &&
                        snapshot_hooks->cir_sidecar &&
                        !writable && !need_flush && !force_bypass_next &&
                        !budget_tail_single_steps &&
                        !(run->irq && *run->irq) &&
                        (run->flags & 0x100ULL) == 0ULL &&
                        inst->state[SnapshotFlags + 8u] == 0u &&
                        run->budget > 0u) {
                        enum WafexStop cir_stop = WafexSlice;
                        struct WafexCirJitHint cir_handoff = {0};
                        const enum WafexCirStepResult cir_rc = WafexCirSidecarTryExecFast(
                            snapshot_hooks->cir_sidecar,
                            inst->state, sizeof inst->state,
                            run, inst->snapshot, n,
                            epoch, chaining_mode,
                            &cir_stop, &cir_handoff);
                        if (cir_rc == WAFEX_CIR_STEP_HANDOFF_JIT) {
                            const unsigned handoff_limit =
                                (direct && !direct_multiblock) ? 1u :
                                (run->budget < max_limit ? (unsigned)run->budget : max_limit);
                            if (direct && !writable && !need_flush && !force_bypass_next &&
                                !budget_tail_single_steps && !(run->irq && *run->irq) &&
                                run->budget > 0u && cir_handoff.fn &&
                                cir_handoff.epoch == epoch && cir_handoff.pc == run->pc &&
                                cir_handoff.mode == chaining_mode &&
                                cir_handoff.table_slot != 0u &&
                                cir_handoff.table_slot <= 0xffffffffULL &&
                                cir_handoff.handle != 0u &&
                                valid_block((WafexSnapshotBlock)cir_handoff.fn,
                                            cir_handoff.count, handoff_limit) &&
                                inline_epoch_is_clean(inst, run, epoch)) {
                                pc = run->pc;
                                handle = cir_handoff.handle;
                                table_slot = cir_handoff.table_slot;
                                block = (WafexSnapshotBlock)cir_handoff.fn;
                                count = cir_handoff.count;
                                writable = 0u;
                                persistent_hit = 1u;
                                block_persistent = 1u;
                                if (hooks->stats) ++hooks->stats->cache_hits;
                                epoch_before = epoch;
                                goto cir_handoff_dispatch;
                            }
                            ++snapshot_hooks->cir_sidecar->stats.miss_handoff_fallback;
                            snapshot_hooks->cir_sidecar->jit_hints[
                                wafex_cir_jit_hint_idx(run->pc)].fn = 0;
                            if (cir_stop != WafexSlice) { stop = cir_stop; break; }
                            if (run->budget == 0u) { stop = WafexSlice; break; }
                            continue;
                        }
                        if (cir_rc == WAFEX_CIR_STEP_EXECUTED) {
                            if (cir_stop != WafexSlice) { stop = cir_stop; break; }
                            if (run->budget == 0u) { stop = WafexSlice; break; }
                            continue;
                        }
                        if (cir_rc == WAFEX_CIR_STEP_FATAL) {
                            stop = cir_stop;
                            break;
                        }
                    }
#endif
                    unsigned bypass = writable || need_flush || force_bypass_next ||
                                      budget_tail_single_steps;
                    if (bypass) limit = 1;
                    unsigned decoded_count = 0;
                    int compiled = 0;
                    unsigned retry_outer = 0;
                    unsigned abort_dispatch = 0;
                    uint64_t used_branch_page2 = 0u;
#if defined(WAFEX_EXPERIMENTAL_CIR_SIDECAR) && WAFEX_EXPERIMENTAL_CIR_SIDECAR
                    int cir_last_bypass_cold = 0;
#endif
                    for (;;) {
                        decoded_count = 0;
                        used_branch_page2 = 0u;
#if defined(WAFEX_EXPERIMENTAL_CIR_SIDECAR) && WAFEX_EXPERIMENTAL_CIR_SIDECAR
                        struct WafexCirSidecar *cir_sc =
                            (snapshot_hooks &&
                             snapshot_hooks->hooks_size >= WAFEX_SNAPSHOT_DISPATCH_CIR_SIDECAR_SIZE)
                                ? snapshot_hooks->cir_sidecar
                                : 0;
                        int cir_bypass_cold = bypass || (cir_sc ? WafexCirSidecarShouldBypassCold(cir_sc, pc) : 0);
                        cir_last_bypass_cold = cir_bypass_cold;
                        if (cir_sc) {
                            cir_sc->compile_window_open = 1u;
                            cir_sc->jit_busy = 1u;
                            cir_sc->compile_bypass_cold = (uint32_t)cir_bypass_cold;
                        }
#endif
                        compiled = hooks->compile_snapshot(
                            hooks->opaque, pc, inst->snapshot, n, &decoded_count,
                            inst->compiled_wasm, sizeof inst->compiled_wasm, limit);
#if defined(WAFEX_EXPERIMENTAL_CIR_SIDECAR) && WAFEX_EXPERIMENTAL_CIR_SIDECAR
                        if (cir_sc) {
                            cir_sc->compile_window_open = 0u;
                            cir_sc->jit_busy = 0u;
                            cir_sc->compile_bypass_cold = 0u;
                        }
                        if (compiled == WafexSnapshotCompileCirDraft) {
                            /* H3 W352: fail closed immediately if no enabled sidecar exists. */
                            if (!cir_sc || !cir_sc->enabled) {
                                if (cir_sc) WafexCirSidecarDiscardDraft(cir_sc);
                                stop = WafexUnsupported;
                                abort_dispatch = 1;
                                break;
                            }
                            /* Codex 17:13 CST: distinct out-of-band CIR draft sentinel.
                             * Close/sync the compile window FIRST, check flush/epoch,
                             * recheck live ASID + leaf_pte RX !W + full bytes, and
                             * redispatch at exact same (pc, budget, retired). */
                            uint64_t draft_after_epoch = epoch;
                            unsigned draft_flush = 0u;
                            if (!synchronize(hooks, &draft_after_epoch, &draft_flush)) {
                                if (cir_sc) WafexCirSidecarDiscardDraft(cir_sc);
                                stop = WafexUnsupported;
                                abort_dispatch = 1;
                                break;
                            }
                            const int draft_epoch_changed = (draft_after_epoch != epoch);
                            if (cir_bypass_cold) {
                                if (cir_sc) {
                                    WafexCirSidecarDiscardDraft(cir_sc);
                                    ++cir_sc->stats.draft_rejected_promote;
                                }
                                stop = WafexUnsupported;
                                abort_dispatch = 1;
                                break;
                            }
                            if (cir_sc) {
                                (void)WafexCirSidecarConsumeDeferredDraft(
                                    cir_sc, pc, inst->snapshot, n,
                                    (int)(draft_flush || need_flush),
                                    draft_epoch_changed);
                                wafex_cir_record_trace(
                                    cir_sc, WAFEX_CIR_TRACE_DRAFT_REDISPATCH,
                                    0u, pc,
                                    pc, run->pc,
                                    run->budget, run->budget,
                                    run->retired, run->retired);
                            }
                            if (draft_epoch_changed) {
                                epoch = draft_after_epoch;
                                inst->active_epoch = epoch;
                            }
                            if (draft_flush) {
                                force_bypass_next = 1;
                            }
                            if (!consume_zero_progress_retry(&zero_progress_retries)) {
                                stop = WafexSlice;
                                abort_dispatch = 1;
                            } else {
                                retry_outer = 1;
                            }
                            break;
                        }
#endif
                        if (compiled == WafexSnapshotCompileNeedBranchPage) {
                            compiled = handle_need_branch_page(
                                inst, run, hooks, pc, n, limit, bypass,
                                &decoded_count, &epoch, &need_flush,
                                &force_bypass_next, &zero_progress_retries,
                                &used_branch_page2, &retry_outer,
                                &abort_dispatch, &stop);
                            if (abort_dispatch || retry_outer) break;
                            if (compiled != WafexSnapshotCompileNeedPage &&
                                compiled != WafexSnapshotCompileBufferTooSmall &&
                                compiled != WafexSnapshotCompileError) {
                                break;
                            }
                        }
                        if (compiled == WafexSnapshotCompileNeedPage) {
                            if (hooks->stats) ++hooks->stats->need_pages;
                            if (decoded_count || n >= 15u || ((pc + n) & 4095)) {
                                if (hooks->stats) ++hooks->stats->compile_failures;
                                stop = WafexUnsupported;
                                abort_dispatch = 1;
                                break;
                            }
                            // A NeedPage result identifies an instruction whose
                            // encoding crosses the current page. Recompile only that
                            // instruction after fetching the next page; the inst->snapshot
                            // compiler and page-dependency contract are both bounded
                            // to this one architectural instruction.
                            unsigned extra_limit = 1;
                            const unsigned extra = fetch(run, pc + n, inst->snapshot + n,
                                                         15u - n, &extra_limit, &writable);
                            if (!extra) { stop = WafexFetchFault; abort_dispatch = 1; break; }
                            n += extra;
                            uint64_t after_second_fetch = epoch;
                            if (!inline_epoch_is_clean(inst, run, epoch) &&
                                !synchronize(hooks, &after_second_fetch, &need_flush)) {
                                stop = WafexUnsupported;
                                abort_dispatch = 1;
                                break;
                            }
                            if (need_flush) force_bypass_next = 1;
                            if (after_second_fetch != epoch) {
                                epoch = after_second_fetch;
                                inst->active_epoch = epoch;
                                if (!consume_zero_progress_retry(&zero_progress_retries)) {
                                    stop = WafexSlice;
                                    abort_dispatch = 1;
                                } else {
                                    retry_outer = 1;
                                }
                                break;
                            }
                            limit = 1;
                            if (writable || need_flush || force_bypass_next || budget_tail_single_steps) limit = 1;
                            decoded_count = 0;
#if defined(WAFEX_EXPERIMENTAL_CIR_SIDECAR) && WAFEX_EXPERIMENTAL_CIR_SIDECAR
                            if (cir_sc) {
                                cir_sc->compile_window_open = 1u;
                                cir_sc->jit_busy = 1u;
                                cir_sc->compile_bypass_cold = 1u;
                            }
#endif
                            compiled = hooks->compile_snapshot(
                                hooks->opaque, pc, inst->snapshot, n, &decoded_count,
                                inst->compiled_wasm, sizeof inst->compiled_wasm, limit);
#if defined(WAFEX_EXPERIMENTAL_CIR_SIDECAR) && WAFEX_EXPERIMENTAL_CIR_SIDECAR
                            if (cir_sc) {
                                cir_sc->compile_window_open = 0u;
                                cir_sc->jit_busy = 0u;
                                cir_sc->compile_bypass_cold = 0u;
                            }
                            if (compiled == WafexSnapshotCompileCirDraft) {
                                if (cir_sc) WafexCirSidecarDiscardDraft(cir_sc);
                                compiled = WafexSnapshotCompileError;
                            }
#endif
                            if (compiled == WafexSnapshotCompileNeedPage && hooks->stats)
                                ++hooks->stats->need_pages;
                            break;
                        }
                        if ((compiled == WafexSnapshotCompileBufferTooSmall ||
                             compiled == WafexSnapshotCompileError) &&
                            limit > 1u) {
                            // Gracefully split oversized blocks (e.g., >65536 B
                            // Wasm emitted on w32 for a 64-insn SSE block) by
                            // halving limit (64->32->16->8->4->2->1) instead
                            // of failing closed to WafexUnsupported + release_all().
                            uint64_t retry_epoch = epoch;
                            unsigned retry_flush = 0;
                            if (!inline_epoch_is_clean(inst, run, epoch) &&
                                !synchronize(hooks, &retry_epoch, &retry_flush)) {
                                stop = WafexUnsupported;
                                abort_dispatch = 1;
                                break;
                            }
                            if (retry_flush) force_bypass_next = 1;
                            if (retry_epoch != epoch || retry_flush) {
                                epoch = retry_epoch;
                                inst->active_epoch = epoch;
                                if (!consume_zero_progress_retry(&zero_progress_retries)) {
                                    stop = WafexSlice;
                                    abort_dispatch = 1;
                                } else {
                                    retry_outer = 1;
                                }
                                break;
                            }
                            limit >>= 1;
                            continue;
                        }
                        break;
                    }
                    if (abort_dispatch) break;
                    if (retry_outer) continue;
                    if (compiled <= 0 || (unsigned)compiled > sizeof inst->compiled_wasm ||
                        !decoded_count || decoded_count > limit) {
                        if (hooks->stats) ++hooks->stats->compile_failures;
                        stop = WafexUnsupported;
                        break;
                    }
                    if (hooks->stats) ++hooks->stats->compiles;

                    uint64_t after_compile = epoch;
                    unsigned compile_flush = 0;
                    // C3-w236: Eliminate redundant synchronize() after every clean cold compile (~24.8K/py312 import).
                    if (!inline_epoch_is_clean(inst, run, epoch) &&
                        !synchronize(hooks, &after_compile, &compile_flush)) {
                        stop = WafexUnsupported;
                        break;
                    }
                    if (after_compile != epoch) {
                        epoch = after_compile;
                        inst->active_epoch = epoch;
                        if (!consume_zero_progress_retry(&zero_progress_retries)) {
                            stop = WafexSlice;
                            break;
                        }
                        continue;
                    }
                    if (compile_flush) {
                        force_bypass_next = 1;
                        if (!consume_zero_progress_retry(&zero_progress_retries)) {
                            stop = WafexSlice;
                            break;
                        }
                        continue;
                    }

                    uint32_t consumed_bytes = 0u;
                    if (hooks->struct_size >= WAFEX_PERSISTENT_DISPATCH_HOOKS_CONSUMED_BYTES_SIZE &&
                        hooks->take_consumed_bytes) {
                        uint32_t cb = hooks->take_consumed_bytes(hooks->opaque);
                        if (cb > 0u && cb <= n && cb <= 0xffffu)
                            consumed_bytes = cb;
                    }
                    if (used_branch_page2 != 0u && has_branch_page_hooks(hooks)) {
                        if (!hooks->prepare_block_2page(hooks->opaque, pc, n,
                                                        used_branch_page2,
                                                        decoded_count, writable)) {
                            stop = WafexUnsupported;
                            break;
                        }
                    } else if (!prepare_block(hooks, pc, n, decoded_count, writable)) {
                        stop = WafexUnsupported;
                        break;
                    }
                    if (used_branch_page2 != 0u &&
                        hooks->struct_size >= WAFEX_PERSISTENT_DISPATCH_HOOKS_RECORD_2PAGE_SIZE &&
                        hooks->record_consumed_source_2page) {
                        const unsigned char *page2_buf =
                            inst->compiled_wasm + (sizeof inst->compiled_wasm - 4096u);
                        if (!hooks->record_consumed_source_2page(hooks->opaque, pc,
                                                                 inst->snapshot, n,
                                                                 consumed_bytes,
                                                                 page2_buf, 4096u)) {
                            stop = WafexUnsupported;
                            break;
                        }
                    } else if (hooks->struct_size >= WAFEX_PERSISTENT_DISPATCH_HOOKS_RECORD_CONSUMED_SIZE &&
                               hooks->record_consumed_source) {
                        if (!hooks->record_consumed_source(hooks->opaque, pc,
                                                           inst->snapshot, n,
                                                           consumed_bytes)) {
                            stop = WafexUnsupported;
                            break;
                        }
                    }
                    bypass = writable || need_flush || force_bypass_next || budget_tail_single_steps;
                    if (bypass && decoded_count != 1) {
                        if (hooks->stats) ++hooks->stats->compile_failures;
                        stop = WafexUnsupported;
                        break;
                    }
                    if (decoded_count != limit && !bypass) limit = decoded_count;
                    count = decoded_count;
                    int installed = hooks->install_block(hooks->opaque, pc,
                        inst->compiled_wasm, (unsigned)compiled, limit, bypass, &handle,
                        &table_slot, &block, &count, &block_persistent);
                    if (installed != WafexPersistentBlockReady) {
                        stop = WafexUnsupported;
                        break;
                    }
                    if (!valid_block(block, count, limit)) {
                        if (!block_persistent)
                            hooks->release_block(hooks->opaque, handle, table_slot);
                        stop = WafexUnsupported;
                        break;
                    }
                    if ((bypass && block_persistent) ||
                        (!block_persistent && !hooks->release_block)) {
                        stop = WafexUnsupported;
                        break;
                    }
#if defined(WAFEX_EXPERIMENTAL_CIR_SIDECAR) && WAFEX_EXPERIMENTAL_CIR_SIDECAR
                    if (snapshot_hooks &&
                        snapshot_hooks->hooks_size >= WAFEX_SNAPSHOT_DISPATCH_CIR_SIDECAR_SIZE &&
                        snapshot_hooks->cir_sidecar) {
                        const int did_promote =
                            WafexCirSidecarNoteJitInstalled(snapshot_hooks->cir_sidecar, pc);
                        if (did_promote) {
                            wafex_cir_record_trace(
                                snapshot_hooks->cir_sidecar,
                                WAFEX_CIR_TRACE_PROMOTE_HANDOFF,
                                (uint32_t)(cir_last_bypass_cold != 0),
                                pc,
                                pc, run->pc,
                                run->budget, run->budget,
                                run->retired, run->retired);
                        }
                    }
#endif
                }
            } else {
                block_persistent = 1;
                if (!valid_block(block, count, limit)) {
                    stop = WafexUnsupported;
                    break;
                }
            }
            if (direct && !writable && block_persistent &&
                (!table_slot || table_slot > 0xffffffffULL)) {
                stop = WafexUnsupported;
                break;
            }
            uint64_t after_install = epoch;
            if (!persistent_hit || need_flush || force_bypass_next ||
                !inline_epoch_is_clean(inst, run, epoch)) {
                if (!synchronize(hooks, &after_install, &need_flush)) {
                    stop = WafexUnsupported;
                    break;
                }
            }
            if (need_flush) force_bypass_next = 1;
            if (after_install != epoch) {
                epoch = after_install;
                inst->active_epoch = epoch;
                if (!block_persistent && hooks->release_block)
                    hooks->release_block(hooks->opaque, handle, table_slot);
                if (!consume_zero_progress_retry(&zero_progress_retries)) {
                    stop = WafexSlice;
                    break;
                }
                continue;
            }
            if (need_flush && block_persistent) {
                stop = WafexUnsupported;
                break;
            }
            epoch_before = epoch;
            if (direct && block_persistent && !writable && table_slot)
                hooks->cache_direct_target(hooks->opaque, run->pc, handle,
                                           table_slot, epoch_before, after_install);
#if defined(WAFEX_EXPERIMENTAL_CIR_SIDECAR) && WAFEX_EXPERIMENTAL_CIR_SIDECAR
            if (block_persistent && !writable && !need_flush && !force_bypass_next &&
                !budget_tail_single_steps && handle && table_slot && block &&
                snapshot_hooks &&
                snapshot_hooks->hooks_size >= WAFEX_SNAPSHOT_DISPATCH_CIR_SIDECAR_SIZE &&
                snapshot_hooks->cir_sidecar &&
                snapshot_hooks->cir_sidecar->chain_enabled >= 2u) {
                WafexCirSidecarNoteJitHint(snapshot_hooks->cir_sidecar, pc, epoch,
                                           handle, table_slot, count, chaining_mode,
                                           (void *)block);
            }
#endif
        }
#if defined(WAFEX_EXPERIMENTAL_CIR_SIDECAR) && WAFEX_EXPERIMENTAL_CIR_SIDECAR
    cir_handoff_dispatch:
#endif
        if (count > run->budget) {
            // install() is required to honor limit. Treat a violation as a
            // rejected block instead of returning an unchanged slice.
            if (hooks && !block_persistent && hooks->release_block)
                hooks->release_block(hooks->opaque, handle, table_slot);
            stop = WafexUnsupported;
            break;
        }
        // Compilation can take long enough for Linux to post an IRQ. Poll
        // again before entering generated code so no newly pending IRQ is
        // delayed by another guest block.
        if (run->irq && *run->irq) {
            if (hooks && !block_persistent && hooks->release_block)
                hooks->release_block(hooks->opaque, handle, table_slot);
            stop = WafexInterrupted;
            break;
        }
        const unsigned dispatch_budget = direct && block_persistent && !writable &&
            table_slot ? (direct_multiblock ?
                (run->budget < WAFEX_SNAPSHOT_DISPATCH_MODE3_BUDGET_CAP ?
                    (unsigned)run->budget : WAFEX_SNAPSHOT_DISPATCH_MODE3_BUDGET_CAP) :
                (run->budget < WAFEX_EXTERNAL_DIRECT_CHAIN_QUANTUM ?
                    (unsigned)run->budget : WAFEX_EXTERNAL_DIRECT_CHAIN_QUANTUM)) :
            (multiblock_ok && block_persistent && !writable ?
                (run->budget < 4096u ? (unsigned)run->budget : 4096u) : 1u);
        if (hooks && !block_persistent && hooks->stats)
            ++hooks->stats->transient_steps;
        store32(inst, SnapshotBudget, dispatch_budget);
        if (direct && block_persistent) {
            if (!writable && table_slot) {
                sync_inline_wasm_tail_cache(inst, hooks, epoch);
                inline_wasm_tail_cache_insert(inst, run->pc, table_slot, epoch);
                bind_inline_wasm_tail_cache_frame(inst, epoch);
            } else {
                unbind_inline_wasm_tail_cache_frame(inst);
            }
            if (!hooks->bind_tail_source(
                    hooks->opaque, handle, table_slot,
                    WAFEX_PERSISTENT_DIRECT_CHAIN_EXIT_SLOT)) {
                hooks->clear_tail_source(hooks->opaque);
                stop = WafexUnsupported;
                break;
            }
            inst->active_tail_source_bound = 1;
            // Binding is an external callback. Poll once more before JIT entry
            // so work performed by the callback cannot hide a pending IRQ.
            if (run->irq && *run->irq) {
                clear_active_tail_source(inst, hooks);
                stop = WafexInterrupted;
                break;
            }
            if (load32(inst, SnapshotBudget) == 0) {
                clear_active_tail_source(inst, hooks);
                stop = WafexSlice;
                break;
            }
        }
        struct WafexPersistentDispatchStats *stats = (struct WafexPersistentDispatchStats *)inst->active_tail_stats;
        if (stats) ++stats->dispatcher_entries;
        store32(inst, SnapshotCompleted, 0u);
        uint64_t reason = block((uintptr_t)inst->state);
        // The Z1 source is cleared before release, fault handling, invalidation,
        // or the next IRQ/budget check. Tail calls have returned as one unit.
        if (direct) clear_active_tail_source(inst, hooks);
        if (inst->active_force_bypass) {
            force_bypass_next = 1;
            inst->active_force_bypass = 0;
        }
        if (hooks && force_bypass_next && !block_persistent)
            force_bypass_next = 0;
        if (hooks && !block_persistent && hooks->release_block)
            hooks->release_block(hooks->opaque, handle, table_slot);
        unsigned remaining = load32(inst, SnapshotBudget);
        if (remaining > dispatch_budget) __builtin_trap();
        unsigned consumed = dispatch_budget - remaining;
        if ((reason == 6 || reason == SnapshotTranslationMiss) &&
            inst->state[SnapshotFaultFlag] &&
            inst->state[SnapshotFaultSignal] == 0 &&
            inst->state[SnapshotFaultVector] == 0 &&
            inst->state[SnapshotFaultCode] == SnapshotSmcSiCode &&
            load16(inst, SnapshotFaultError) == SnapshotSmcRedispatch) {
            // Post-store Case-B dual-VA SMC redispatch: store already committed
            // and EmitSnapshotFault already wrote FEX-decoder-exact NextGuestRIP
            // into SnapshotRip (zero custom x86 length decoder!). Clear synthetic
            // fault fields, advance run->pc, clamp budget/retired, return WafexSlice.
            inst->state[SnapshotFaultFlag] = 0;
            inst->state[SnapshotFaultSignal] = 0;
            inst->state[SnapshotFaultVector] = 0;
            inst->state[SnapshotFaultCode] = 0;
            __builtin_memset(inst->state + SnapshotFaultError, 0, 2);
            __builtin_memcpy(&run->pc, inst->state + SnapshotRip, 8);
            if (multiblock_ok) {
                const unsigned completed = load32(inst, SnapshotCompleted);
                if (consumed > dispatch_budget ||
                    completed > dispatch_budget - consumed)
                    __builtin_trap();
                const uint64_t total = (uint64_t)consumed + completed;
                const uint64_t charged = total ? total : 1u;
                const uint64_t retired = charged < run->budget ? charged : run->budget;
                run->blocks += direct ? (uint64_t)inst->active_tail_transitions + 1u : 1u;
                run->budget -= retired;
                run->retired += retired;
            } else {
                const unsigned completed = load32(inst, SnapshotCompleted);
                const unsigned retired = completed ? completed : 1u;
                const unsigned clamped = retired <= run->budget ? retired : (unsigned)run->budget;
                ++run->blocks;
                run->budget -= clamped;
                run->retired += clamped;
            }
            stop = WafexSlice;
            break;
        }
        if (reason == 6) { // WasmExitReason::GuestFault
            uint64_t rip;
            __builtin_memcpy(&rip, inst->state + SnapshotRip, 8);
            if (!run->bind_memory || !inst->state[SnapshotFaultFlag] ||
                (!direct && !multiblock_ok && (count != 1 || rip != pc)) ||
                (direct && !direct_multiblock && count != 1))
                __builtin_trap();
            run->exception = (struct WafexExceptionInfo){
                .vector = inst->state[SnapshotFaultVector], .signal = inst->state[SnapshotFaultSignal],
                .code = inst->state[SnapshotFaultCode], .error = (uint16_t)load32(inst, SnapshotFaultError),
            };
            // These are faults, not traps after an instruction. Leave RIP,
            // budget and retirement at the last completed boundary.
            if (direct) {
                const unsigned completed = load32(inst, SnapshotCompleted);
                if (consumed > dispatch_budget ||
                    completed > dispatch_budget - consumed) __builtin_trap();
                const uint64_t total = (uint64_t)consumed + completed;
                const uint64_t retired = total < run->budget ? total : run->budget;
                run->blocks += (uint64_t)inst->active_tail_transitions + 1u;
                run->retired += retired;
                run->budget -= retired;
            } else if (multiblock_ok) {
                const unsigned completed = load32(inst, SnapshotCompleted);
                if (consumed > dispatch_budget ||
                    completed > dispatch_budget - consumed)
                    __builtin_trap();
                const uint64_t total = (uint64_t)consumed + completed;
                const uint64_t retired = total < run->budget ? total : run->budget;
                ++run->blocks;
                run->retired += retired;
                run->budget -= retired;
            } else {
                const unsigned completed = load32(inst, SnapshotCompleted);
                if (completed > run->budget) __builtin_trap();
                ++run->blocks;
                run->retired += completed;
                run->budget -= completed;
            }
            __builtin_memcpy(&run->pc, inst->state + SnapshotRip, 8);
            stop = WafexException;
            break;
        }
        if (reason == SnapshotTranslationMiss) {
            if (!run->bind_memory || !inst->state[SnapshotFaultFlag]) __builtin_trap();
            __builtin_memcpy(&run->fault_address, inst->state + SnapshotFaultAddress, 8);
            unsigned write = run->fault_access == WafexWrite || run->fault_access == WafexReadWrite;
            if (run->fault_access == WafexExecute || write != !!(inst->state[SnapshotFaultError] & 2))
                __builtin_trap();
            // The cold exit has materialized the register inst->state immediately
            // before the missing access. Charge only completed instructions.
            unsigned completed = load32(inst, SnapshotCompleted);
            __builtin_memcpy(&run->pc, inst->state + SnapshotRip, 8);
            if (direct || multiblock_ok) {
                if (consumed > dispatch_budget ||
                    completed > dispatch_budget - consumed) __builtin_trap();
                const uint64_t total = (uint64_t)consumed + completed;
                const uint64_t retired = total < run->budget ? total : run->budget;
                run->blocks += direct ? (uint64_t)inst->active_tail_transitions + 1u : 1u;
                run->retired += retired;
                run->budget -= retired;
            } else {
                if (completed > run->budget || run->pc < pc || run->pc - pc >= n ||
                    (!completed) != (run->pc == pc)) __builtin_trap();
                ++run->blocks;
                run->retired += completed;
                run->budget -= completed;
            }
            stop = WafexDataFault;
            break;
        }
        if (reason == 0 && consumed == 0 && run->irq && *run->irq) {
            __builtin_memcpy(&run->pc, inst->state + SnapshotRip, 8);
            stop = WafexInterrupted;
            break;
        }
        if (multiblock_ok && reason == 0 && consumed == 0) {
            // Exact-budget blocks can yield before executing their entry BB.
            // With opt-in yield_budget_tail, return WafexSlice directly once
            // this slice has already made progress instead of compiling a
            // transient limit=1 tail cascade (Z3 W69: 62-66% of steady wall).
            if (yield_budget_tail && run->retired > retired_at_entry) {
                __builtin_memcpy(&run->pc, inst->state + SnapshotRip, 8);
                stop = WafexSlice;
                break;
            }
            // Retry once at a one-instruction limit so an oversized cached
            // block cannot cause a zero-progress slice or an unbounded loop.
            __builtin_memcpy(&run->pc, inst->state + SnapshotRip, 8);
            if (!run->budget || !consume_zero_progress_retry(&zero_progress_retries)) {
                stop = WafexSlice;
                break;
            }
            force_bypass_next = 1;
            if (prior_zp_in_slice && run->budget < max_limit)
                budget_tail_single_steps = (unsigned)run->budget;
            prior_zp_in_slice = 1;
            continue;
        }
        if (!multiblock_ok && remaining != 0) __builtin_trap();
        if (!hooks && i == n) ++run->hits;
        if (persistent_hit) ++run->hits;
        if (direct) {
            if (!consumed) __builtin_trap();
            const uint64_t retired = consumed < run->budget ? consumed : run->budget;
            run->blocks += (uint64_t)inst->active_tail_transitions + 1u;
            run->budget -= retired;
            run->retired += retired;
        } else if (multiblock_ok) {
            // Multi-BB snapshots charge exact guest instructions into
            // SnapshotBudget at each completed BB boundary.
            if (!consumed) __builtin_trap();
            const uint64_t retired = consumed < run->budget ? consumed : run->budget;
            ++run->blocks;
            run->budget -= retired;
            run->retired += retired;
        } else {
            ++run->blocks;
            run->budget -= count;
            run->retired += count;
        }
        __builtin_memcpy(&run->pc, inst->state + SnapshotRip, 8);
        if (reason == 0) {
            // All accepted block exits above charge at least one guest
            // instruction. Any prior callback-only retries are now reset.
            zero_progress_retries = 0;
            if (budget_tail_single_steps) {
                --budget_tail_single_steps;
                if (budget_tail_single_steps) force_bypass_next = 1;
            }
#if defined(WAFEX_EXPERIMENTAL_CIR_SIDECAR) && WAFEX_EXPERIMENTAL_CIR_SIDECAR
            // H3 W548: post-JIT direct CIR fast-loop (chain_mode >= 3 only,
            // default OFF; requires in-chain strict rebind). Preserves JIT
            // priority via jit_hints check and runs full live
            // authorize_exec_block() on every JIT->CIR entry.
            if (direct && hooks && !need_flush && !force_bypass_next &&
                !budget_tail_single_steps &&
                !(yield_budget_tail && multiblock_ok &&
                  run->retired > retired_at_entry && run->budget < max_limit) &&
                !(run->irq && *run->irq) &&
                (run->flags & 0x100ULL) == 0ULL &&
                inst->state[SnapshotFlags + 8u] == 0u &&
                run->budget > 0u &&
                snapshot_hooks &&
                snapshot_hooks->hooks_size >= WAFEX_SNAPSHOT_DISPATCH_CIR_SIDECAR_SIZE &&
                snapshot_hooks->cir_sidecar &&
                snapshot_hooks->cir_sidecar->enabled &&
                snapshot_hooks->cir_sidecar->chain_enabled >= 3u &&
                inline_epoch_is_clean(inst, run, epoch)) {
                enum WafexStop cir_stop = WafexSlice;
                struct WafexCirJitHint cir_handoff = {0};
                const enum WafexCirStepResult cir_rc = WafexCirSidecarTryExecFast(
                    snapshot_hooks->cir_sidecar,
                    inst->state, sizeof inst->state,
                    run, 0, 0u,
                    epoch, chaining_mode,
                    &cir_stop, &cir_handoff);
                if (cir_rc == WAFEX_CIR_STEP_HANDOFF_JIT) {
                    const unsigned handoff_limit =
                        (direct && !direct_multiblock) ? 1u :
                        (run->budget < max_limit ? (unsigned)run->budget : max_limit);
                    if (!force_bypass_next && !budget_tail_single_steps &&
                        !(run->irq && *run->irq) && run->budget > 0u &&
                        cir_handoff.fn && cir_handoff.epoch == epoch &&
                        cir_handoff.pc == run->pc &&
                        cir_handoff.mode == chaining_mode &&
                        cir_handoff.table_slot != 0u &&
                        cir_handoff.table_slot <= 0xffffffffULL &&
                        cir_handoff.handle != 0u &&
                        valid_block((WafexSnapshotBlock)cir_handoff.fn,
                                    cir_handoff.count, handoff_limit) &&
                        inline_epoch_is_clean(inst, run, epoch)) {
                        ++snapshot_hooks->cir_sidecar->stats.jit_to_cir_fast_hits;
                        pc = run->pc;
                        handle = cir_handoff.handle;
                        table_slot = cir_handoff.table_slot;
                        block = (WafexSnapshotBlock)cir_handoff.fn;
                        count = cir_handoff.count;
                        writable = 0u;
                        persistent_hit = 1u;
                        block_persistent = 1u;
                        if (hooks->stats) ++hooks->stats->cache_hits;
                        epoch_before = epoch;
                        goto cir_handoff_dispatch;
                    }
                    ++snapshot_hooks->cir_sidecar->stats.miss_handoff_fallback;
                    snapshot_hooks->cir_sidecar->jit_hints[
                        wafex_cir_jit_hint_idx(run->pc)].fn = 0;
                    if (cir_stop != WafexSlice) { stop = cir_stop; break; }
                    if (run->budget == 0u) { stop = WafexSlice; break; }
                    continue;
                }
                if (cir_rc == WAFEX_CIR_STEP_EXECUTED) {
                    ++snapshot_hooks->cir_sidecar->stats.jit_to_cir_fast_hits;
                    if (cir_stop != WafexSlice) { stop = cir_stop; break; }
                    if (run->budget == 0u) { stop = WafexSlice; break; }
                    continue;
                }
                if (cir_rc == WAFEX_CIR_STEP_FATAL) {
                    stop = cir_stop;
                    break;
                }
                ++snapshot_hooks->cir_sidecar->stats.jit_to_cir_fast_fallback;
            }
#endif
            continue;
        }
        // WasmExitReason::DecodedSyscall leaves RIP on the instruction, while
        // the Linux execution boundary expects the architectural return RIP.
        if (reason != 7) __builtin_trap();
        uint64_t rcx;
        __builtin_memcpy(&rcx, inst->state + SnapshotGpr + 8, 8);
        if (rcx != run->pc + 2) __builtin_trap();
        run->pc = rcx;
        stop = WafexSyscall;
        break;
    }
    if (block && !hooks && run->release) run->release();
    unbind_inline_wasm_tail_cache_frame(inst);
    store64(inst, WAFEX_SNAPSHOT_FRAME_EXIT_FUNCTION_LINKER_OFFSET, 0);
    inst->active_hooks = 0;
    inst->active_run = 0;
    inst->active_tail_fast_mode = 0;
    inst->active_tail_source_bound = 0;
    inst->active_inline_wasm_tail_cache = 0;
    inst->active_inline_tail_epoch_ptr = 0;
    inst->active_tail_miss_reasons = 0;
#if defined(WAFEX_EXPERIMENTAL_CIR_SIDECAR) && WAFEX_EXPERIMENTAL_CIR_SIDECAR
    inst->active_cir_sidecar = 0;
#endif
    leave_x87(inst, &run->x87);
    __builtin_memcpy(run->gpr, inst->state + SnapshotGpr, 16 * 8);
    if (avx_high)
        __builtin_memcpy(avx_high, inst->state + SnapshotAvxHigh,
                         16 * sizeof *avx_high);
    __builtin_memcpy(run->xmm, inst->state + SnapshotXmm, 16 * sizeof *run->xmm);
    __builtin_memcpy(&run->fs_base, inst->state + SnapshotFsBase, 8);
    __builtin_memcpy(&run->gs_base, inst->state + SnapshotGsBase, 8);
    run->mxcsr = load32(inst, SnapshotMxcsr);
    run->flags = flags(inst);
    if (hooks && stop == WafexUnsupported) {
        clear_resolved_tail_cache(inst);
        wipe_inline_wasm_tail_cache(inst);
        inst->active_epoch = 0;
        (void)hooks->release_all(hooks->opaque);
    }
    if (hooks && hooks->stats) {
        if (run->retired >= retired_at_entry)
            hooks->stats->retired_instructions += run->retired - retired_at_entry;
        if (hooks->take_evictions)
            hooks->stats->evictions += hooks->take_evictions(hooks->opaque);
    }
    return stop;
}

enum WafexStop WafexDispatchPersistentInstance(
    struct WafexSnapshotDispatchInstance *inst,
    struct WafexRun *run,
    const struct WafexPersistentDispatchHooks *hooks,
    const struct WafexSnapshotDispatchHooks *snapshot_hooks) {
    const enum WafexStop unsupported = WafexUnsupported;
    if (!inst || ((uintptr_t)inst & 63u)) return WafexUnsupported;
    if (!hooks)
        return dispatch(inst, run, 0, 0);
    if (!hooks->lookup_block && !hooks->install_block)
        return hooks->enable_direct_chaining ? unsupported
                                             : dispatch(inst, run, 0, 0);
    if (hooks->version != WAFEX_PERSISTENT_DISPATCH_HOOKS_VERSION ||
        hooks->struct_size < WAFEX_PERSISTENT_DISPATCH_HOOKS_V3_BASE_SIZE ||
        !hooks->lookup_block ||
        !hooks->prepare_block || !hooks->compile_snapshot ||
        !hooks->install_block || !hooks->release_block || !hooks->release_all ||
        !hooks->sync_invalidation ||
        (hooks->enable_direct_chaining &
         ~(3u | WAFEX_PERSISTENT_CHAIN_YIELD_BUDGET_TAIL)) ||
        ((hooks->enable_direct_chaining & 1u) &&
         (!hooks->bind_direct_chaining || !hooks->cache_direct_target ||
          !has_tail_source_hooks(hooks)))) {
        if (hooks->version == WAFEX_PERSISTENT_DISPATCH_HOOKS_VERSION &&
            hooks->struct_size >= WAFEX_PERSISTENT_DISPATCH_HOOKS_V3_BASE_SIZE &&
            hooks->release_all)
            (void)hooks->release_all(hooks->opaque);
        return WafexUnsupported;
    }
    return dispatch(inst, run, hooks, snapshot_hooks);
}

#ifndef WAFEX_DISPATCH_NO_LEGACY_GLOBAL
enum WafexStop WafexDispatchSnapshots(struct WafexRun *run) {
    return dispatch(&DefaultInstance, run, 0, 0);
}

enum WafexStop WafexDispatchPersistent(
    struct WafexRun *run,
    const struct WafexPersistentDispatchHooks *hooks) {
    return WafexDispatchPersistentWithSnapshotHooks(run, hooks, 0);
}

enum WafexStop WafexDispatchPersistentWithSnapshotHooks(
    struct WafexRun *run,
    const struct WafexPersistentDispatchHooks *hooks,
    const struct WafexSnapshotDispatchHooks *snapshot_hooks) {
    return WafexDispatchPersistentInstance(&DefaultInstance, run, hooks,
                                           snapshot_hooks);
}
#endif

#if WAFEX_EXT_CACHE_BATCH_GROUPS
static int has_batch_hooks(const struct WafexPersistentDispatchHooks *hooks) {
    return hooks &&
           hooks->version == WAFEX_PERSISTENT_DISPATCH_HOOKS_VERSION &&
           hooks->struct_size >= WAFEX_PERSISTENT_DISPATCH_HOOKS_BATCH_SIZE &&
           hooks->compile_batch && hooks->install_batch;
}

int WafexPersistentDispatchHasBatchHooks(
    const struct WafexPersistentDispatchHooks *hooks) {
    return has_batch_hooks(hooks);
}
#endif

int WafexPersistentDispatchReleaseAll(
    const struct WafexPersistentDispatchHooks *hooks) {
    if (!hooks || hooks->version != WAFEX_PERSISTENT_DISPATCH_HOOKS_VERSION ||
        hooks->struct_size < WAFEX_PERSISTENT_DISPATCH_HOOKS_V3_BASE_SIZE ||
        !hooks->release_all) return 0;
    return hooks->release_all(hooks->opaque);
}
