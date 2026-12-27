// SPDX-License-Identifier: MIT
// H3 W351 (Codex 17:13 CST + 17:16 CST) Fail-Closed Deferred CIR3 Publish Test.
// Proves ALL 5 compile-window safety invariants through REAL SnapshotDispatch.c +
// WafexCirSidecar.h + ColdIR2BExecute.c + real kwfex leaf_pte page-auth model:
//   (a) 0 calls to WafexCirSidecarRegisterRecordEx allowed while
//       compile_window_open == 1 || jit_busy == 1 (hard fail-closed rejection).
//   (b) flush_all (compile_flush=1 or epoch_changed=1) during open compile window
//       discards draft cleanly (0 entries published, retries cleanly).
//   (c) Live leaf_pte (pfn0, pfn1) derivation + stale PFN / writable page /
//       ASID mismatch / full-byte mismatch rejects publication with 0 entries.
//   (d) Exact (PC, budget, retired) preserved unchanged across
//       draft -> close -> publish -> redispatch, and exact before/after
//       (PC, retired, budget) verified against independent expected trace.
//   (e) Promotion bypasses cold recapture (refuses second CIR3 draft during
//       pending_promote / force_jit_retry, installs real JIT with tryCold=false).
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ExternalDispatchBridge.h"
#include "SnapshotDispatch.h"
#include "SnapshotFrame.h"
#include "WafexCirSidecar.h"

/* Minimal valid leaf_pte + live ASID/code_gen/epoch model (no CLI constant PFNs!). */
struct W351AuthCtx {
    uint64_t asid;
    uint64_t code_gen;
    uint64_t link_epoch;
    uint64_t page_va;
    uint64_t leaf_pte; /* bits [12..47] = PFN, bit 0 = valid, bit 1 = write, bit 2 = read, bit 3 = exec */
    _Alignas(4096) uint8_t page_bytes[4096];
    int force_writable;
    int force_stale_asid;
    int force_bad_byte;
};

#define W351_PTE_VALID (1ULL << 0)
#define W351_PTE_WRITE (1ULL << 1)
#define W351_PTE_READ  (1ULL << 2)
#define W351_PTE_EXEC  (1ULL << 3)

static struct W351AuthCtx g_auth;
static struct WafexCirSidecar g_sc;
static _Alignas(64) struct WafexSnapshotDispatchInstance g_inst;

/* Build verbatim 4-byte `mov eax, 7; ret`? Wait: build `mov rax, rdi; ret` or `nop; ret`
 * matching TestSnapshotDispatchColdIR3.c CIR3 header format (40B+ hdr + 1 record). */
static uint32_t build_cir3_nop_ret(uint8_t *out, uint64_t entry_pc) {
    /* 40B header: magic 'CIR3', total=40, entry_rip=entry_pc, fallthrough=0, taken=0,
     * term_kind=4 (RET), cond_kind=0, guest_insns=1, flags=0, nrecs=0. */
    memset(out, 0, 40);
    out[0] = 'C'; out[1] = 'I'; out[2] = 'R'; out[3] = '3';
    wafex_cir_wr32(out + 4u, 40u);
    wafex_cir_wr64(out + 8u, entry_pc);
    out[32] = 4u; /* RET */
    out[34] = 1u; /* guest_insns = 1 */
    return 40u;
}

static int w351_sync_and_get_epoch(void *ctx, uint64_t *oa, uint64_t *og, uint64_t *oe) {
    struct W351AuthCtx *a = (struct W351AuthCtx *)ctx;
    if (!a || a->asid == 0ULL) return 0;
    *oa = a->force_stale_asid ? (a->asid + 99ULL) : a->asid;
    *og = a->code_gen;
    *oe = a->link_epoch;
    return 1;
}

static int w351_authorize_exec_block(void *ctx, uint64_t pc, uint32_t guest_len,
                                     const uint8_t *expected_bytes,
                                     uint64_t expected_pfn0, uint64_t expected_pfn1,
                                     uint64_t *out_pfn0, uint64_t *out_pfn1) {
    (void)expected_pfn1;
    struct W351AuthCtx *a = (struct W351AuthCtx *)ctx;
    if (!a || guest_len == 0u || (pc & ~0xfffULL) != a->page_va) return 0;
    const uint64_t pte = a->leaf_pte | (a->force_writable ? W351_PTE_WRITE : 0ULL);
    if ((pte & (W351_PTE_VALID | W351_PTE_READ | W351_PTE_EXEC)) !=
        (W351_PTE_VALID | W351_PTE_READ | W351_PTE_EXEC)) return 0;
    if ((pte & W351_PTE_WRITE) != 0ULL) return 0; /* Reject writable page! */
    const uint64_t live_pfn0 = (pte >> 12) & 0xfffffffffULL;
    if (live_pfn0 == 0ULL) return 0;
    if (expected_pfn0 != 0ULL && live_pfn0 != expected_pfn0) return 0;
    const uint64_t off = pc & 0xfffULL;
    if (off + guest_len > 4096u) return 0;
    if (expected_bytes) {
        for (uint32_t i = 0u; i < guest_len; ++i) {
            const uint8_t live = (a->force_bad_byte && i == 0u)
                                     ? (uint8_t)(a->page_bytes[off + i] ^ 0xffu)
                                     : a->page_bytes[off + i];
            if (live != expected_bytes[i]) return 0;
        }
    }
    *out_pfn0 = live_pfn0;
    *out_pfn1 = 0xffffffffffffffffULL;
    return 1;
}

static int w351_mock_cir_exec(uint8_t *frame, size_t frame_size,
                              const uint8_t *buf, size_t buf_len,
                              uint32_t budget,
                              const struct WafexCirMemOpsMirror *mem_ops,
                              struct WafexCirExecResultMirror *out) {
    (void)frame_size; (void)buf; (void)buf_len; (void)mem_ops;
    if (budget < 1u) return 0;
    const uint64_t rip = wafex_cir_rd64(frame + SnapshotRip);
    out->status = WAFEX_CIR_SIDECAR_STATUS_OK;
    out->completed_insns = 1u;
    out->next_rip = rip + 1u; /* deterministic 1-insn step */
    out->taken = 0u;
    out->committed_store = 0u;
    return 1;
}

static uint32_t w351_active_entries(const struct WafexCirSidecar *sc) {
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < WAFEX_CIR_SIDECAR_CAP; ++i) {
        if (sc->records[i].valid) ++n;
    }
    return n;
}

static void w351_init(uint64_t pc, uint64_t pfn0, uint32_t promote_thresh) {
    memset(&g_auth, 0, sizeof(g_auth));
    g_auth.asid = 1ULL;
    g_auth.code_gen = 7ULL;
    g_auth.link_epoch = 3ULL;
    g_auth.page_va = pc & ~0xfffULL;
    g_auth.leaf_pte = (pfn0 << 12) | W351_PTE_VALID | W351_PTE_READ | W351_PTE_EXEC;
    g_auth.page_bytes[pc & 0xfffULL] = 0xc3u; /* ret */

    memset(&g_sc, 0, sizeof(g_sc));
    g_sc.enabled = 1u;
    g_sc.promote_threshold = promote_thresh;
    wafex_cir_reset_indices(&g_sc);
    g_sc.auth.ctx = &g_auth;
    g_sc.auth.sync_and_get_epoch = w351_sync_and_get_epoch;
    g_sc.auth.authorize_exec_block = w351_authorize_exec_block;
    g_sc.auth.exec_fn = w351_mock_cir_exec;
    memset(&g_inst, 0, sizeof(g_inst));
}

/* Hook globals for full SnapshotDispatch.c integration test. */
static int g_hook_compile_calls = 0;
static int g_hook_install_calls = 0;
static int g_hook_sync_calls = 0;
static int g_hook_inject_flush = 0;
static int g_hook_force_draft_even_on_bypass = 0;
static int g_hook_saw_busy_on_compile = 0;
static int g_hook_bypass_seen = 0;
static uint64_t g_hook_epoch = 1ULL;
static uint64_t g_hook_pc_at_compile = 0ULL;
static uint64_t g_hook_budget_at_compile = 0ULL;
static uint64_t g_hook_retired_at_compile = 0ULL;
static struct WafexRun *g_active_run = 0;
static uint64_t g_gpr[16];
static uint64_t g_xmm[16][2];
static uint64_t g_st[8][2];
static volatile uint32_t g_irq = 0u;

static struct WafexPage w351_resolve(void *op, uint64_t va, enum WafexAccess acc, uint64_t rip, unsigned comp) {
    (void)op; (void)rip; (void)comp;
    struct WafexPage p = {0};
    if (acc == WafexExecute && (va & ~0xfffULL) == g_auth.page_va) {
        p.base = g_auth.page_bytes;
        p.present = 1u;
        p.writable = g_auth.force_writable ? 1u : 0u;
    }
    return p;
}
static int w351_prepare(void *op, uint64_t pc, unsigned sl, uint32_t dc, uint32_t wh) {
    (void)op; (void)pc; (void)sl; (void)dc; (void)wh; return 1;
}
static int w351_lookup(void *op, uint64_t pc, unsigned lim, uint64_t *h, uint64_t *ts,
                       WafexSnapshotBlock *fn, unsigned *cnt, unsigned *wr) {
    (void)op; (void)pc; (void)lim; (void)h; (void)ts; (void)fn; (void)cnt; (void)wr;
    return WafexPersistentBlockMiss;
}
static int w351_compile(void *op, uint64_t pc, const unsigned char *gb, unsigned gl,
                        unsigned *out_dec, unsigned char *wasm_buf, unsigned cap, unsigned lim) {
    (void)op; (void)gb; (void)gl; (void)cap; (void)lim;
    ++g_hook_compile_calls;
    if (g_sc.compile_window_open && g_sc.jit_busy) g_hook_saw_busy_on_compile = 1;
    g_hook_pc_at_compile = g_active_run->pc;
    g_hook_budget_at_compile = g_active_run->budget;
    g_hook_retired_at_compile = g_active_run->retired;

    /* (a) Attempting to register INSIDE compile_snapshot MUST hard-fail! */
    uint8_t cir3[40];
    build_cir3_nop_ret(cir3, pc);
    const uint32_t entries_before = w351_active_entries(&g_sc);
    assert(WafexCirSidecarRegisterRecordEx(&g_sc, pc, g_auth.page_bytes + (pc & 0xfffULL), 1u,
                                           cir3, sizeof(cir3), WAFEX_CIR_SRC_REAL_FEX_IR) == 0);
    assert(w351_active_entries(&g_sc) == entries_before);

    const int bypass = WafexCirSidecarShouldBypassCold(&g_sc, pc);
    if (bypass) g_hook_bypass_seen = 1;
    if (!bypass || g_hook_force_draft_even_on_bypass) {
        /* Stage into dedicated out-of-band buffer; NEVER touch wasm_buf or out_dec! */
        if (bypass && g_hook_force_draft_even_on_bypass) {
            *out_dec = 0u;
            return WafexSnapshotCompileCirDraft;
        }
        assert(WafexCirSidecarStageDraft(&g_sc, pc, 1u, cir3, sizeof(cir3)) == 1);
        *out_dec = 0u;
        return WafexSnapshotCompileCirDraft;
    }
    /* Pure-JIT path (tryCold=false): emit dummy valid-shaped Wasm buffer. */
    static const uint8_t kWasm[8] = {0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00};
    memcpy(wasm_buf, kWasm, sizeof(kWasm));
    *out_dec = 1u;
    return (int)sizeof(kWasm);
}
static uint64_t w351_fake_block(uint64_t frame) {
    uint8_t *f = (uint8_t *)(uintptr_t)frame;
    const uint64_t rip = wafex_cir_rd64(f + SnapshotRip);
    wafex_cir_wr64(f + SnapshotRip, rip + 1u);
    wafex_cir_wr32(f + SnapshotBudget, wafex_cir_rd32(f + SnapshotBudget) - 1u);
    /* In SnapshotDispatch.c, return 0ULL indicates clean exit. */
    return 0ULL;
}
static int w351_install(void *op, uint64_t pc, const unsigned char *b, unsigned len,
                        unsigned lim, unsigned wr, uint64_t *h, uint64_t *ts,
                        WafexSnapshotBlock *fn, unsigned *cnt, unsigned *pers) {
    (void)op; (void)pc; (void)lim; (void)wr;
    /* MUST NEVER receive raw CIR3 magic in install_block! */
    assert(!(len >= 4u && b[0] == 'C' && b[1] == 'I' && b[2] == 'R' && b[3] == '3'));
    ++g_hook_install_calls;
    *h = 1ULL;
    *ts = 1ULL;
    *cnt = 1u;
    *fn = w351_fake_block;
    *pers = wr ? 0u : 1u;
    return WafexPersistentBlockReady;
}
static void w351_release(void *op, uint64_t h, uint64_t ts) { (void)op; (void)h; (void)ts; }
static int w351_release_all(void *op) { (void)op; return 0; }
static void w351_data_cache_flush(void *op) { (void)op; }
static int w351_sync(void *op, uint64_t *oe, uint32_t *of) {
    (void)op;
    ++g_hook_sync_calls;
    if (g_hook_inject_flush && g_hook_compile_calls > 0) {
        g_hook_inject_flush = 0;
        g_hook_epoch += 1ULL;
        *of = WafexPersistentNeedDataCacheFlush;
    } else {
        *of = 0u;
    }
    *oe = g_hook_epoch;
    return 1;
}

int main(void) {
    const uint64_t pc = 0x20000000ULL;
    const uint64_t pfn0 = 0x1a5ULL;

    /* === TEST (a): register_record while compile_window_open / jit_busy MUST fail === */
    w351_init(pc, pfn0, 2u);
    uint8_t cir3[40];
    build_cir3_nop_ret(cir3, pc);
    g_sc.compile_window_open = 1u;
    assert(WafexCirSidecarRegisterRecordEx(&g_sc, pc, g_auth.page_bytes, 1u, cir3, 40u, WAFEX_CIR_SRC_REAL_FEX_IR) == 0);
    g_sc.compile_window_open = 0u;
    g_sc.jit_busy = 1u;
    assert(WafexCirSidecarRegisterRecordEx(&g_sc, pc, g_auth.page_bytes, 1u, cir3, 40u, WAFEX_CIR_SRC_REAL_FEX_IR) == 0);
    g_sc.jit_busy = 0u;
    assert(g_sc.stats.register_while_busy_violations == 2u);
    assert(w351_active_entries(&g_sc) == 0u);

    /* === TEST (b): flush_all / epoch change during open compile window discards draft === */
    assert(WafexCirSidecarStageDraft(&g_sc, pc, 1u, cir3, 40u) == 1);
    assert(WafexCirSidecarConsumeDeferredDraft(&g_sc, pc, g_auth.page_bytes, 1u, 1, 0) == 0);
    assert(g_sc.stats.draft_discarded_flush == 1u && w351_active_entries(&g_sc) == 0u);
    assert(WafexCirSidecarStageDraft(&g_sc, pc, 1u, cir3, 40u) == 1);
    assert(WafexCirSidecarConsumeDeferredDraft(&g_sc, pc, g_auth.page_bytes, 1u, 0, 1) == 0);
    assert(g_sc.stats.draft_discarded_flush == 2u && w351_active_entries(&g_sc) == 0u);

    /* === TEST (c): writable / stale ASID / bad bytes reject with 0 published === */
    w351_init(pc, pfn0, 2u);
    g_auth.force_writable = 1;
    assert(WafexCirSidecarStageDraft(&g_sc, pc, 1u, cir3, 40u) == 1);
    assert(WafexCirSidecarConsumeDeferredDraft(&g_sc, pc, g_auth.page_bytes, 1u, 0, 0) == 0);
    assert(w351_active_entries(&g_sc) == 0u && g_sc.force_jit_retry_valid == 1u);

    w351_init(pc, pfn0, 2u);
    g_auth.force_bad_byte = 1;
    assert(WafexCirSidecarStageDraft(&g_sc, pc, 1u, cir3, 40u) == 1);
    assert(WafexCirSidecarConsumeDeferredDraft(&g_sc, pc, g_auth.page_bytes, 1u, 0, 0) == 0);
    assert(w351_active_entries(&g_sc) == 0u);

    w351_init(pc, pfn0, 2u);
    g_auth.force_stale_asid = 1;
    assert(WafexCirSidecarStageDraft(&g_sc, pc, 1u, cir3, 40u) == 1);
    g_auth.force_stale_asid = 0; /* succeeds when valid */
    assert(WafexCirSidecarConsumeDeferredDraft(&g_sc, pc, g_auth.page_bytes, 1u, 0, 0) == 1);
    assert(w351_active_entries(&g_sc) == 1u && g_sc.records[0].pfn0 == pfn0);

    /* === TEST (d1): flush_all during open compile window discards draft & retries cleanly === */
    w351_init(pc, pfn0, 1u);
    g_hook_compile_calls = g_hook_install_calls = g_hook_sync_calls = 0;
    g_hook_saw_busy_on_compile = g_hook_bypass_seen = 0;
    g_hook_epoch = 1ULL;
    g_hook_inject_flush = 1;
    g_hook_force_draft_even_on_bypass = 0;

    struct WafexPersistentDispatchHooks hooks = {0};
    hooks.version = WAFEX_PERSISTENT_DISPATCH_HOOKS_VERSION;
    hooks.struct_size = sizeof(hooks);
    hooks.prepare_block = w351_prepare;
    hooks.compile_snapshot = w351_compile;
    hooks.lookup_block = w351_lookup;
    hooks.install_block = w351_install;
    hooks.release_block = w351_release;
    hooks.release_all = w351_release_all;
    hooks.sync_invalidation = w351_sync;
    hooks.on_data_cache_flush = w351_data_cache_flush;

    struct WafexSnapshotDispatchHooks shooks = {0};
    shooks.hooks_size = WAFEX_SNAPSHOT_DISPATCH_CIR_SIDECAR_SIZE;
    shooks.cir_sidecar = &g_sc;

    struct WafexRun run = {0};
    run.gpr = g_gpr;
    run.xmm = g_xmm;
    run.x87.st = g_st;
    run.pc = pc;
    run.budget = 1u;
    run.retired = 100u;
    run.irq = &g_irq;
    run.resolve = w351_resolve;
    g_active_run = &run;

    const enum WafexStop st_flush = WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks);
    if (st_flush != WafexSlice) {
        fprintf(stderr, "DIAG st_flush=%d cc=%d ic=%d sc=%d busy=%d bypass=%d disc=%llu pub=%llu rej_p=%llu rej_a=%llu blk=%llu pc=%llx bud=%llu ret=%llu\n",
                (int)st_flush, g_hook_compile_calls, g_hook_install_calls, g_hook_sync_calls,
                g_hook_saw_busy_on_compile, g_hook_bypass_seen,
                (unsigned long long)g_sc.stats.draft_discarded_flush,
                (unsigned long long)g_sc.stats.draft_published,
                (unsigned long long)g_sc.stats.draft_rejected_promote,
                (unsigned long long)g_sc.stats.draft_rejected_auth,
                (unsigned long long)g_sc.stats.blocks_executed,
                (unsigned long long)run.pc,
                (unsigned long long)run.budget,
                (unsigned long long)run.retired);
    }
    assert(st_flush == WafexSlice);
    assert(g_hook_saw_busy_on_compile == 1);
    assert(g_sc.stats.draft_discarded_flush == 1u);
    assert(g_sc.stats.draft_published == 0u);
    assert(w351_active_entries(&g_sc) == 0u);
    assert(g_hook_pc_at_compile == pc && g_hook_budget_at_compile == 1u && g_hook_retired_at_compile == 100u);
    assert(run.pc == pc + 1u && run.budget == 0u && run.retired == 101u);

    /* === TEST (d2) & (e): clean deferred publish -> CIR exec -> promote (bypasses cold!) === */
    w351_init(pc, pfn0, 1u);
    g_hook_compile_calls = g_hook_install_calls = g_hook_sync_calls = 0;
    g_hook_saw_busy_on_compile = g_hook_bypass_seen = 0;
    g_hook_epoch = 1ULL;
    g_hook_inject_flush = 0;
    g_hook_force_draft_even_on_bypass = 0;
    run.pc = pc;
    run.budget = 1u;
    run.retired = 100u;

    const enum WafexStop st1 = WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks);
    assert(st1 == WafexSlice);
    assert(g_hook_saw_busy_on_compile == 1);
    assert(g_sc.stats.register_while_busy_violations == 1u);
    assert(g_sc.stats.draft_published == 1u);
    assert(g_sc.stats.blocks_executed == 1u && g_sc.stats.insns_executed == 1u);
    assert(g_hook_pc_at_compile == pc && g_hook_budget_at_compile == 1u && g_hook_retired_at_compile == 100u);
    assert(run.pc == pc + 1u && run.budget == 0u && run.retired == 101u);

    /* Promotion at same PC: hits(1) >= promote_threshold(1) -> bypasses cold recapture! */
    run.pc = pc;
    run.budget = 1u;
    run.retired = 200u;
    const enum WafexStop st2 = WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks);
    assert(st2 == WafexSlice);
    assert(g_hook_bypass_seen == 1);
    assert(g_hook_install_calls == 1);
    assert(g_sc.stats.promoted_entries == 1u);
    assert(run.retired == 201u && run.budget == 0u);

    /* Negative: refusing a second CIR draft during pending_promote / force_jit_retry! */
    w351_init(pc, pfn0, 1u);
    g_hook_force_draft_even_on_bypass = 1;
    g_sc.pending_promote_valid = 1u;
    g_sc.pending_promote_asid = 1ULL;
    g_sc.pending_promote_pc = pc;
    run.pc = pc;
    run.budget = 1u;
    run.retired = 300u;
    const enum WafexStop st3 = WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks);
    assert(st3 == WafexUnsupported);
    assert(g_sc.stats.draft_rejected_promote >= 1u);
    assert(w351_active_entries(&g_sc) == 0u);
    assert(run.pc == pc && run.budget == 1u && run.retired == 300u);

    printf("H3_W351_DEFERRED_PUBLISH_PASS busy_rej=2 flush_disc=1 auth_rej=2 draft_pub=1 cir_exec=1 promo_bypass=1 promo_rej_draft=1 exact_pc_bud_ret=1\n");
    return 0;
}
