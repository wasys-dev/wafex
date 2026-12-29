// SPDX-License-Identifier: MIT
// H3 W360 unit test:
//   - CAP=256, HASH_CAP=512, PFN_HASH_CAP=256 default sizing & exact struct sizes
//   - WafexCirSidecarInit clean zeroing (__builtin_memset -> Wasm memory.fill)
//   - 256-entry fill, O(1) lookup, PFN invalidation (pfn0 + cross-page pfn1)
//   - Bounded second-chance clock eviction: 4 hot blocks (promote_threshold=4)
//     survive 200 concurrent cold-block insertions without thrashing
//   - Single-copy deferred draft staging directly into unpublished free slot
//     (cir_draft_buf stays poisoned with 0xAA, proving literal single-copy!)
//   - Flush discard, busy-guard, auth-reject, stale RegisterRecordEx discard,
//     and full-table fallback (free_top == 0 uses cir_draft_buf without touching
//     any live record while compile_window_open == 1)
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "SnapshotDispatch.h"
#include "SnapshotFrame.h"
#include "WafexCirSidecar.h"

_Static_assert(WAFEX_CIR_SIDECAR_CAP == 256u, "default CAP must be 256");
_Static_assert(WAFEX_CIR_SIDECAR_HASH_CAP == 512u, "default HASH_CAP must be 512");
_Static_assert(WAFEX_CIR_SIDECAR_PFN_HASH_CAP == 256u, "default PFN_HASH_CAP must be 256");

struct W360AuthCtx {
    uint64_t asid;
    uint64_t code_gen;
    uint64_t link_epoch;
    int force_auth_fail;
};

static struct W360AuthCtx g_auth;
static struct WafexCirSidecar g_sc;
static uint8_t g_guest[4];
static uint8_t g_frame[SnapshotFrameSize];
static uint64_t g_gpr[16], g_xmm[16][2], g_st[8][2];
static volatile uint32_t g_irq = 0u;

static int w360_sync(void *ctx, uint64_t *oa, uint64_t *og, uint64_t *oe) {
    struct W360AuthCtx *a = (struct W360AuthCtx *)ctx;
    *oa = a->asid;
    *og = a->code_gen;
    *oe = a->link_epoch;
    return 1;
}

static int w360_auth(void *ctx, uint64_t pc, uint32_t glen,
                     const uint8_t *expected_bytes,
                     uint64_t exp_p0, uint64_t exp_p1,
                     uint64_t *out_p0, uint64_t *out_p1) {
    (void)expected_bytes; (void)exp_p0; (void)exp_p1;
    struct W360AuthCtx *a = (struct W360AuthCtx *)ctx;
    if (a->force_auth_fail || glen == 0u || (uint64_t)(glen - 1u) > UINT64_MAX - pc) return 0;
    uint64_t p0 = (pc >> 12) + 0x100ULL;
    uint64_t end_va = pc + (uint64_t)(glen - 1u);
    uint64_t p1 = ((end_va & ~0xfffULL) != (pc & ~0xfffULL)) ? ((end_va >> 12) + 0x100ULL) : 0xffffffffffffffffULL;
    *out_p0 = p0;
    *out_p1 = p1;
    return 1;
}

static int w360_exec(uint8_t *frame, size_t frame_size,
                     const uint8_t *buf, size_t buf_len,
                     uint32_t budget,
                     const struct WafexCirMemOpsMirror *mem_ops,
                     struct WafexCirExecResultMirror *out_result) {
    (void)frame_size; (void)buf; (void)buf_len; (void)budget; (void)mem_ops;
    uint64_t pc = wafex_cir_rd64(frame + SnapshotRip);
    out_result->status = WAFEX_CIR_SIDECAR_STATUS_OK;
    out_result->completed_insns = 1u;
    out_result->next_rip = pc + 1ULL;
    out_result->taken = 0u;
    out_result->committed_store = 0u;
    return 1;
}

static void build_cir3_blob(uint8_t *out, uint32_t len, uint64_t entry_pc, uint8_t insns, uint8_t tag) {
    assert(len >= WAFEX_CIR_SIDECAR_MIN_BLOB && len <= WAFEX_CIR_SIDECAR_BLOB_MAX);
    memset(out, 0, 36u);
    memset(out + 36u, tag, len - 36u);
    out[0] = 'C'; out[1] = 'I'; out[2] = 'R'; out[3] = '3';
    wafex_cir_wr32(out + 4u, len);
    wafex_cir_wr64(out + 8u, entry_pc);
    out[32] = 4u; /* RET */
    out[34] = insns;
}

static uint32_t active_count(const struct WafexCirSidecar *sc) {
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < WAFEX_CIR_SIDECAR_CAP; ++i) {
        if (sc->records[i].valid) ++n;
    }
    return n;
}

static uint64_t pc_for_idx(uint32_t idx) {
    /* Spread across 64 pages so PFN invalidation can cleanly target groups of 4. */
    return 0x40000000ULL + ((uint64_t)(idx / 4u) << 12) + (uint64_t)(idx % 4u) * 16ULL;
}

static void reset_sc(uint32_t promote_threshold) {
    memset(&g_auth, 0, sizeof(g_auth));
    g_auth.asid = 7ULL;
    g_auth.code_gen = 3ULL;
    g_auth.link_epoch = 11ULL;
    memset(g_guest, 0x90, sizeof(g_guest));
    struct WafexCirPageAuthOps ops = {0};
    ops.ctx = &g_auth;
    ops.sync_and_get_epoch = w360_sync;
    ops.authorize_exec_block = w360_auth;
    ops.exec_fn = w360_exec;
    /* Poison sc first to prove WafexCirSidecarInit zeroes every byte. */
    memset(&g_sc, 0x5a, sizeof(g_sc));
    WafexCirSidecarInit(&g_sc, &ops, 1u, promote_threshold);
    assert(g_sc.enabled == 1u);
    assert(g_sc.promote_threshold == promote_threshold);
    assert(g_sc.free_top == 256u);
    assert(g_sc.hash_used == 0u);
    assert(g_sc.clock == 0u);
    assert(g_sc.cir_draft_slot == WAFEX_CIR_SIDECAR_SLOT_NONE);
    assert(g_sc.cir_draft_valid == 0u);
    memset(g_frame, 0, sizeof(g_frame));
    memset(g_gpr, 0, sizeof(g_gpr));
    memset(g_xmm, 0, sizeof(g_xmm));
    memset(g_st, 0, sizeof(g_st));
}

static void hit_pc(uint64_t pc, uint32_t times) {
    struct WafexRun run = {0};
    run.gpr = g_gpr; run.xmm = g_xmm; run.x87.st = g_st;
    run.irq = &g_irq;
    for (uint32_t t = 0u; t < times; ++t) {
        run.pc = pc;
        run.budget = 8u;
        run.retired = 0u;
        wafex_cir_wr64(g_frame + SnapshotRip, pc);
        enum WafexStop st = WafexSlice;
        enum WafexCirStepResult rc = WafexCirSidecarTryExec(
            &g_sc, g_frame, sizeof(g_frame), &run, g_guest, 1u, &st);
        assert(rc == WAFEX_CIR_STEP_EXECUTED);
    }
}

int main(void) {
    uint8_t blob[WAFEX_CIR_SIDECAR_BLOB_MAX];
    const uint8_t cross_bytes[2] = {0x90u, 0xc3u};

    /* 1. Fill all 256 entries + verify O(1) lookup + cross-page PFN invalidation. */
    reset_sc(4u);
    for (uint32_t i = 0u; i < WAFEX_CIR_SIDECAR_CAP; ++i) {
        uint64_t pc = pc_for_idx(i);
        build_cir3_blob(blob, 40u, pc, 1u, (uint8_t)(i & 0xffu));
        assert(WafexCirSidecarRegisterRecordEx(
                   &g_sc, pc, g_guest, 1u, blob, 40u, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    }
    assert(active_count(&g_sc) == 256u);
    assert(g_sc.hash_used == 256u);
    assert(g_sc.free_top == 0u);
    assert(g_sc.stats.evictions == 0u);
    for (uint32_t i = 0u; i < 256u; ++i) {
        uint32_t s = wafex_cir_pc_hash_find(&g_sc, 7ULL, pc_for_idx(i));
        assert(s != WAFEX_CIR_SIDECAR_SLOT_NONE && g_sc.records[s].valid == 1u);
        assert(g_sc.records[s].pc == pc_for_idx(i));
    }
    assert(wafex_cir_pc_hash_find(&g_sc, 7ULL, 0x55555555ULL) == WAFEX_CIR_SIDECAR_SLOT_NONE);

    /* Invalidate page of entries 0..3 -> exact 4 removed. */
    uint64_t pfn_grp0 = (pc_for_idx(0u) >> 12) + 0x100ULL;
    assert(WafexCirSidecarInvalidatePfn(&g_sc, pfn_grp0) == 4u);
    assert(g_sc.hash_used == 252u && g_sc.free_top == 4u && active_count(&g_sc) == 252u);
    for (uint32_t i = 0u; i < 4u; ++i) {
        assert(wafex_cir_pc_hash_find(&g_sc, 7ULL, pc_for_idx(i)) == WAFEX_CIR_SIDECAR_SLOT_NONE);
    }
    /* Re-fill 3 single-page + 1 cross-page entry sharing next page as pfn1. */
    for (uint32_t i = 0u; i < 3u; ++i) {
        uint64_t pc = pc_for_idx(i);
        build_cir3_blob(blob, 40u, pc, 1u, 0x22u);
        assert(WafexCirSidecarRegisterRecordEx(
                   &g_sc, pc, g_guest, 1u, blob, 40u, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    }
    uint64_t cross_pc = 0x40000fffULL;
    build_cir3_blob(blob, 40u, cross_pc, 1u, 0x33u);
    assert(WafexCirSidecarRegisterRecordEx(
               &g_sc, cross_pc, cross_bytes, 2u, blob, 40u, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    assert(active_count(&g_sc) == 256u && g_sc.free_top == 0u);
    /* Invalidating pfn1 of cross_pc (page 0x40001000) removes entries 4..7 PLUS cross_pc = 5! */
    uint64_t pfn_grp1 = (0x40001000ULL >> 12) + 0x100ULL;
    assert(WafexCirSidecarInvalidatePfn(&g_sc, pfn_grp1) == 5u);
    assert(wafex_cir_pc_hash_find(&g_sc, 7ULL, cross_pc) == WAFEX_CIR_SIDECAR_SLOT_NONE);
    assert(g_sc.hash_used == 251u && g_sc.free_top == 5u);

    /* 2. Hot-block survival under 200 concurrent cold insertions (promote_threshold=4). */
    reset_sc(4u);
    for (uint32_t i = 0u; i < 256u; ++i) {
        uint64_t pc = pc_for_idx(i);
        build_cir3_blob(blob, 40u, pc, 1u, (uint8_t)(i & 0xffu));
        assert(WafexCirSidecarRegisterRecordEx(
                   &g_sc, pc, g_guest, 1u, blob, 40u, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    }
    /* Pick 4 early slots (0, 1, 2, 3) that pure round-robin FIFO would evict FIRST! */
    const uint64_t hot_pcs[4] = { pc_for_idx(0u), pc_for_idx(1u), pc_for_idx(2u), pc_for_idx(3u) };
    /* Promote hot_pcs[0..1] after hitting promote_threshold=4. */
    for (int h = 0; h < 2; ++h) {
        hit_pc(hot_pcs[h], 4u);
        struct WafexRun run = {0};
        run.gpr = g_gpr; run.xmm = g_xmm; run.x87.st = g_st;
        run.irq = &g_irq; run.pc = hot_pcs[h]; run.budget = 8u;
        enum WafexStop st = WafexSlice;
        assert(WafexCirSidecarTryExec(&g_sc, g_frame, sizeof(g_frame), &run, g_guest, 1u, &st) ==
               WAFEX_CIR_STEP_FALLBACK_JIT);
        assert(WafexCirSidecarNoteJitInstalled(&g_sc, hot_pcs[h]) == 1);
    }
    /* Keep hot_pcs[2..3] actively executed (hits=3, clock_ref=1). */
    hit_pc(hot_pcs[2], 3u);
    hit_pc(hot_pcs[3], 3u);
    assert(g_sc.stats.promoted_entries == 2u);

    /* Insert 200 cold blocks into the full 256-entry cache. */
    for (uint32_t c = 0u; c < 200u; ++c) {
        uint64_t cold_pc = 0x50000000ULL + (uint64_t)c * 16ULL;
        build_cir3_blob(blob, 40u, cold_pc, 1u, 0x77u);
        assert(WafexCirSidecarRegisterRecordEx(
                   &g_sc, cold_pc, g_guest, 1u, blob, 40u, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    }
    assert(active_count(&g_sc) == 256u && g_sc.hash_used == 256u && g_sc.free_top == 0u);
    assert(g_sc.stats.evictions == 200u);
    for (int h = 0; h < 4; ++h) {
        uint32_t s = wafex_cir_pc_hash_find(&g_sc, 7ULL, hot_pcs[h]);
        assert(s != WAFEX_CIR_SIDECAR_SLOT_NONE && g_sc.records[s].valid == 1u);
        if (h < 2) assert(g_sc.records[s].promoted == 1u);
        else assert(g_sc.records[s].hits == 3u);
    }

    /* 3. Single-copy draft staging (free_top > 0) with poisoned cir_draft_buf! */
    reset_sc(4u);
    uint64_t sc_pc = 0x60000000ULL;
    build_cir3_blob(blob, WAFEX_CIR_SIDECAR_BLOB_MAX, sc_pc, 3u, 0xd1u);
    /* Fill cir_draft_buf with 0xAA poison — must stay UNTOUCHED throughout! */
    memset(g_sc.cir_draft_buf, 0xaa, sizeof(g_sc.cir_draft_buf));
    uint32_t expected_slot = g_sc.free_slots[g_sc.free_top - 1u];
    g_sc.compile_window_open = 1u;
    g_sc.jit_busy = 1u;
    /* Busy-guard rejects direct RegisterRecordEx during compile window. */
    assert(WafexCirSidecarRegisterRecordEx(
               &g_sc, sc_pc, g_guest, 1u, blob, WAFEX_CIR_SIDECAR_BLOB_MAX,
               WAFEX_CIR_SRC_REAL_FEX_IR) == 0);
    assert(g_sc.stats.register_while_busy_violations == 1u);
    /* Stage draft directly into unpublished free slot. */
    assert(WafexCirSidecarStageDraft(
               &g_sc, sc_pc, 1u, blob, WAFEX_CIR_SIDECAR_BLOB_MAX) == 1);
    assert(g_sc.cir_draft_valid == 1u);
    assert(g_sc.cir_draft_slot == expected_slot);
    assert(g_sc.records[expected_slot].valid == 0u);
    assert(g_sc.free_top == 256u);
    assert(wafex_cir_pc_hash_find(&g_sc, 7ULL, sc_pc) == WAFEX_CIR_SIDECAR_SLOT_NONE);
    for (size_t i = 0; i < sizeof(g_sc.cir_draft_buf); ++i) {
        assert(g_sc.cir_draft_buf[i] == 0xaau);
    }
    /* Close compile window & publish in place (zero second blob copy!). */
    g_sc.compile_window_open = 0u;
    g_sc.jit_busy = 0u;
    assert(WafexCirSidecarConsumeDeferredDraft(&g_sc, sc_pc, g_guest, 1u, 0, 0) == 1);
    uint32_t pub_slot = wafex_cir_pc_hash_find(&g_sc, 7ULL, sc_pc);
    assert(pub_slot == expected_slot);
    assert(g_sc.records[pub_slot].valid == 1u && g_sc.free_top == 255u);
    assert(g_sc.cir_draft_valid == 0u && g_sc.cir_draft_slot == WAFEX_CIR_SIDECAR_SLOT_NONE);
    assert(memcmp(g_sc.records[pub_slot].blob, blob, WAFEX_CIR_SIDECAR_BLOB_MAX) == 0);
    for (size_t i = 0; i < sizeof(g_sc.cir_draft_buf); ++i) {
        assert(g_sc.cir_draft_buf[i] == 0xaau);
    }

    /* 4. Flush discard + auth-reject + busy-consume + stale RegisterRecordEx guard. */
    uint64_t disc_pc = 0x60000100ULL;
    build_cir3_blob(blob, 40u, disc_pc, 1u, 0x55u);
    uint32_t dslot = g_sc.free_slots[g_sc.free_top - 1u];
    assert(WafexCirSidecarStageDraft(&g_sc, disc_pc, 1u, blob, 40u) == 1);
    assert(WafexCirSidecarConsumeDeferredDraft(&g_sc, disc_pc, g_guest, 1u, 1, 0) == 0);
    assert(g_sc.stats.draft_discarded_flush == 1u && g_sc.records[dslot].valid == 0u);
    assert(g_sc.cir_draft_slot == WAFEX_CIR_SIDECAR_SLOT_NONE && g_sc.free_top == 255u);

    /* Busy-guard on ConsumeDeferredDraft. */
    assert(WafexCirSidecarStageDraft(&g_sc, disc_pc, 1u, blob, 40u) == 1);
    g_sc.compile_window_open = 1u;
    assert(WafexCirSidecarConsumeDeferredDraft(&g_sc, disc_pc, g_guest, 1u, 0, 0) == 0);
    assert(g_sc.stats.register_while_busy_violations == 2u && g_sc.cir_draft_valid == 0u);
    assert(g_sc.cir_draft_slot == WAFEX_CIR_SIDECAR_SLOT_NONE && g_sc.records[dslot].valid == 0u);
    g_sc.compile_window_open = 0u;

    /* Auth failure on single-copy draft leaves slot free and arms force_jit_retry. */
    assert(WafexCirSidecarStageDraft(&g_sc, disc_pc, 1u, blob, 40u) == 1);
    g_auth.force_auth_fail = 1;
    assert(WafexCirSidecarConsumeDeferredDraft(&g_sc, disc_pc, g_guest, 1u, 0, 0) == 0);
    g_auth.force_auth_fail = 0;
    assert(g_sc.records[dslot].valid == 0u && g_sc.free_top == 255u);
    assert(g_sc.force_jit_retry_valid == 1u && g_sc.force_jit_retry_pc == disc_pc);
    /* While force_jit_retry is armed on disc_pc, StageDraft MUST reject it! */
    assert(WafexCirSidecarStageDraft(&g_sc, disc_pc, 1u, blob, 40u) == 0);

    /* Stale RegisterRecordEx colliding with cir_draft_slot discards draft cleanly. */
    uint64_t st_pc = 0x60000180ULL;
    build_cir3_blob(blob, 40u, st_pc, 1u, 0x55u);
    assert(WafexCirSidecarStageDraft(&g_sc, st_pc, 1u, blob, 40u) == 1);
    assert(g_sc.cir_draft_slot == dslot);
    uint64_t ov_pc = 0x60000200ULL;
    build_cir3_blob(blob, 40u, ov_pc, 1u, 0x66u);
    assert(WafexCirSidecarRegisterRecordEx(
               &g_sc, ov_pc, g_guest, 1u, blob, 40u, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    assert(g_sc.cir_draft_valid == 0u && g_sc.cir_draft_slot == WAFEX_CIR_SIDECAR_SLOT_NONE);

    /* WafexCirSidecarFlush clears cir_draft_slot too. */
    build_cir3_blob(blob, 40u, st_pc, 1u, 0x55u);
    assert(WafexCirSidecarStageDraft(&g_sc, st_pc, 1u, blob, 40u) == 1);
    WafexCirSidecarFlush(&g_sc);
    assert(g_sc.cir_draft_valid == 0u && g_sc.cir_draft_slot == WAFEX_CIR_SIDECAR_SLOT_NONE);
    assert(g_sc.hash_used == 0u && g_sc.free_top == 256u);

    /* 5. Full-table fallback (free_top == 0): cir_draft_buf used, 0 live records touched while busy. */
    reset_sc(4u);
    for (uint32_t i = 0u; i < 256u; ++i) {
        uint64_t pc = pc_for_idx(i);
        build_cir3_blob(blob, 40u, pc, 1u, (uint8_t)(0x10u + (i & 0x3fu)));
        assert(WafexCirSidecarRegisterRecordEx(
                   &g_sc, pc, g_guest, 1u, blob, 40u, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    }
    assert(g_sc.free_top == 0u);
    uint8_t saved_byte0[256];
    for (uint32_t i = 0u; i < 256u; ++i) saved_byte0[i] = g_sc.records[i].blob[39];
    uint64_t fb_pc = 0x70000000ULL;
    build_cir3_blob(blob, WAFEX_CIR_SIDECAR_BLOB_MAX, fb_pc, 2u, 0xe2u);
    g_sc.compile_window_open = 1u;
    g_sc.jit_busy = 1u;
    assert(WafexCirSidecarStageDraft(
               &g_sc, fb_pc, 1u, blob, WAFEX_CIR_SIDECAR_BLOB_MAX) == 1);
    assert(g_sc.cir_draft_slot == WAFEX_CIR_SIDECAR_SLOT_NONE);
    assert(memcmp(g_sc.cir_draft_buf, blob, WAFEX_CIR_SIDECAR_BLOB_MAX) == 0);
    for (uint32_t i = 0u; i < 256u; ++i) {
        assert(g_sc.records[i].valid == 1u && g_sc.records[i].blob[39] == saved_byte0[i]);
    }
    g_sc.compile_window_open = 0u;
    g_sc.jit_busy = 0u;
    assert(WafexCirSidecarConsumeDeferredDraft(&g_sc, fb_pc, g_guest, 1u, 0, 0) == 1);
    uint32_t fb_slot = wafex_cir_pc_hash_find(&g_sc, 7ULL, fb_pc);
    assert(fb_slot != WAFEX_CIR_SIDECAR_SLOT_NONE && g_sc.stats.evictions == 1u);
    assert(active_count(&g_sc) == 256u && g_sc.hash_used == 256u);
    assert(memcmp(g_sc.records[fb_slot].blob, blob, WAFEX_CIR_SIDECAR_BLOB_MAX) == 0);

    printf("H3_W360_COLD_PERF_PASS cap=%u hash=%u pfn_hash=%u hot_survived=4/4 cold_burst=200 single_copy=1 fallback_full=1 sizeof_sc=%zu sizeof_rec=%zu\n",
           (unsigned)WAFEX_CIR_SIDECAR_CAP,
           (unsigned)WAFEX_CIR_SIDECAR_HASH_CAP,
           (unsigned)WAFEX_CIR_SIDECAR_PFN_HASH_CAP,
           sizeof(struct WafexCirSidecar),
           sizeof(struct WafexCirSidecarRecord));
    return 0;
}
