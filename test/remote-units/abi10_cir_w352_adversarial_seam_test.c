// SPDX-License-Identifier: MIT
// H3 W352 Adversarial End-to-End Seam Audit Test for Deferred CIR3 Publish:
//   (f) Cross-page (pfn0 != pfn1) deferred draft publish:
//       - valid RX !W on both pages -> publishes with has_pfn1=1, pfn0=pfnA, pfn1=pfnB
//       - page 2 unmapped (pfn1=0), writable (W), non-exec (NX), or byte-flipped -> 0 entries!
//   (g) uint64_t overflow PC (pc=UINT64_MAX, guest_len=2) -> cleanly rejected (0 entries, no UBSan)!
//   (h) Stale draft overwritten by second StageDraft -> only second draft published!
//   (i) Full table + deferred draft publish -> clean clock eviction (evictions=1, hash_used=32)!
//   (j) compile_snapshot returning -5 when cir_sc == NULL -> immediate WafexUnsupported (1 compile call)!
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ExternalDispatchBridge.h"
#include "SnapshotDispatch.h"
#include "SnapshotFrame.h"
#include "WafexCirSidecar.h"

#define W352_PTE_VALID (1ULL << 0)
#define W352_PTE_WRITE (1ULL << 1)
#define W352_PTE_READ  (1ULL << 2)
#define W352_PTE_EXEC  (1ULL << 3)

struct W352CrossAuthCtx {
    uint64_t asid;
    uint64_t code_gen;
    uint64_t link_epoch;
    uint64_t page0_va;
    uint64_t page1_va;
    uint64_t pte0;
    uint64_t pte1;
    int p1_unmapped;
    int p1_writable;
    int p1_noexec;
    int p1_bad_byte;
    _Alignas(4096) uint8_t page0[4096];
    _Alignas(4096) uint8_t page1[4096];
};

static struct W352CrossAuthCtx g_ctx;
static struct WafexCirSidecar g_sc;
static _Alignas(64) struct WafexSnapshotDispatchInstance g_inst;

static uint32_t build_cir3_hdr(uint8_t *out, uint64_t entry_pc, uint8_t insns) {
    memset(out, 0, 40);
    out[0] = 'C'; out[1] = 'I'; out[2] = 'R'; out[3] = '3';
    wafex_cir_wr32(out + 4u, 40u);
    wafex_cir_wr64(out + 8u, entry_pc);
    out[32] = 4u; /* RET */
    out[34] = insns;
    return 40u;
}

static int w352_sync(void *ctx, uint64_t *oa, uint64_t *og, uint64_t *oe) {
    struct W352CrossAuthCtx *a = (struct W352CrossAuthCtx *)ctx;
    if (!a || a->asid == 0ULL) return 0;
    *oa = a->asid; *og = a->code_gen; *oe = a->link_epoch;
    return 1;
}

static int w352_auth(void *ctx, uint64_t pc, uint32_t glen,
                     const uint8_t *expected_bytes,
                     uint64_t exp_p0, uint64_t exp_p1,
                     uint64_t *out_p0, uint64_t *out_p1) {
    (void)exp_p0; (void)exp_p1;
    struct W352CrossAuthCtx *a = (struct W352CrossAuthCtx *)ctx;
    if (!a || glen == 0u || (uint64_t)(glen - 1u) > UINT64_MAX - pc) return 0;
    uint64_t p0_va = pc & ~0xfffULL;
    uint64_t p1_va = (pc + (uint64_t)(glen - 1u)) & ~0xfffULL;
    if (p0_va != a->page0_va) return 0;
    if ((a->pte0 & (W352_PTE_VALID | W352_PTE_READ | W352_PTE_EXEC)) !=
        (W352_PTE_VALID | W352_PTE_READ | W352_PTE_EXEC)) return 0;
    if ((a->pte0 & W352_PTE_WRITE) != 0ULL) return 0;
    uint64_t pfn0 = (a->pte0 >> 12) & 0xfffffffffULL;
    uint64_t pfn1 = 0xffffffffffffffffULL;
    if (p1_va != p0_va) {
        if (p1_va != a->page1_va || a->p1_unmapped) return 0;
        uint64_t pte1 = a->pte1;
        if (a->p1_writable) pte1 |= W352_PTE_WRITE;
        if (a->p1_noexec) pte1 &= ~W352_PTE_EXEC;
        if ((pte1 & (W352_PTE_VALID | W352_PTE_READ | W352_PTE_EXEC)) !=
            (W352_PTE_VALID | W352_PTE_READ | W352_PTE_EXEC)) return 0;
        if ((pte1 & W352_PTE_WRITE) != 0ULL) return 0;
        pfn1 = (pte1 >> 12) & 0xfffffffffULL;
        if (pfn1 == 0ULL) return 0;
    }
    if (expected_bytes) {
        for (uint32_t i = 0u; i < glen; ++i) {
            uint64_t va = pc + i;
            uint8_t live = 0u;
            if ((va & ~0xfffULL) == a->page0_va) {
                live = a->page0[va & 0xfffULL];
            } else {
                live = a->page1[va & 0xfffULL];
                if (a->p1_bad_byte) live ^= 0xffu;
            }
            if (live != expected_bytes[i]) return 0;
        }
    }
    *out_p0 = pfn0;
    *out_p1 = pfn1;
    return 1;
}

static uint32_t active_count(const struct WafexCirSidecar *sc) {
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < WAFEX_CIR_SIDECAR_CAP; ++i) {
        if (sc->records[i].valid) ++n;
    }
    return n;
}

static void init_cross(void) {
    memset(&g_ctx, 0, sizeof(g_ctx));
    g_ctx.asid = 1ULL; g_ctx.code_gen = 9ULL; g_ctx.link_epoch = 4ULL;
    g_ctx.page0_va = 0x20000000ULL;
    g_ctx.page1_va = 0x20001000ULL;
    g_ctx.pte0 = (0x1a5ULL << 12) | W352_PTE_VALID | W352_PTE_READ | W352_PTE_EXEC;
    g_ctx.pte1 = (0x2b6ULL << 12) | W352_PTE_VALID | W352_PTE_READ | W352_PTE_EXEC;
    memset(g_ctx.page0, 0x90, sizeof(g_ctx.page0));
    memset(g_ctx.page1, 0xc3, sizeof(g_ctx.page1));
    memset(&g_sc, 0, sizeof(g_sc));
    g_sc.enabled = 1u;
    g_sc.promote_threshold = 2u;
    wafex_cir_reset_indices(&g_sc);
    g_sc.auth.ctx = &g_ctx;
    g_sc.auth.sync_and_get_epoch = w352_sync;
    g_sc.auth.authorize_exec_block = w352_auth;
    memset(&g_inst, 0, sizeof(g_inst));
}

/* Hooks for Test (j): compile_snapshot returns -5 when cir_sc == NULL */
static int g_null_sc_compile_calls = 0;
static uint64_t g_gpr[16], g_xmm[16][2], g_st[8][2];
static volatile uint32_t g_irq = 0u;
static struct WafexPage j_resolve(void *op, uint64_t va, enum WafexAccess acc, uint64_t rip, unsigned comp) {
    (void)op; (void)rip; (void)comp;
    struct WafexPage p = {0};
    if (acc == WafexExecute && (va & ~0xfffULL) == g_ctx.page0_va) {
        p.base = g_ctx.page0; p.present = 1u; p.writable = 0u;
    }
    return p;
}
static int j_prepare(void *op, uint64_t pc, unsigned sl, uint32_t dc, uint32_t wh) {
    (void)op; (void)pc; (void)sl; (void)dc; (void)wh; return 1;
}
static int j_lookup(void *op, uint64_t pc, unsigned lim, uint64_t *h, uint64_t *ts,
                    WafexSnapshotBlock *fn, unsigned *cnt, unsigned *wr) {
    (void)op; (void)pc; (void)lim; (void)h; (void)ts; (void)fn; (void)cnt; (void)wr;
    return WafexPersistentBlockMiss;
}
static int j_compile(void *op, uint64_t pc, const unsigned char *gb, unsigned gl,
                     unsigned *out_dec, unsigned char *wb, unsigned cap, unsigned lim) {
    (void)op; (void)pc; (void)gb; (void)gl; (void)wb; (void)cap; (void)lim;
    ++g_null_sc_compile_calls;
    *out_dec = 0u;
    return WafexSnapshotCompileCirDraft;
}
static int j_install(void *op, uint64_t pc, const unsigned char *b, unsigned len,
                     unsigned lim, unsigned wr, uint64_t *h, uint64_t *ts,
                     WafexSnapshotBlock *fn, unsigned *cnt, unsigned *pers) {
    (void)op; (void)pc; (void)b; (void)len; (void)lim; (void)wr;
    (void)h; (void)ts; (void)fn; (void)cnt; (void)pers;
    return WafexPersistentBlockMiss;
}
static void j_release(void *op, uint64_t h, uint64_t ts) { (void)op; (void)h; (void)ts; }
static int j_release_all(void *op) { (void)op; return 0; }
static void j_flush(void *op) { (void)op; }
static int j_sync(void *op, uint64_t *oe, uint32_t *of) {
    (void)op; *oe = 1ULL; *of = 0u; return 1;
}

int main(void) {
    const uint64_t cross_pc = 0x20000fffULL;
    const uint8_t cross_bytes[2] = {0x90u, 0xc3u};
    uint8_t cir3[40];

    /* === (f1) Cross-page valid RX !W on BOTH pages -> publishes with pfn0 + pfn1 === */
    init_cross();
    build_cir3_hdr(cir3, cross_pc, 2u);
    assert(WafexCirSidecarStageDraft(&g_sc, cross_pc, 2u, cir3, 40u) == 1);
    assert(WafexCirSidecarConsumeDeferredDraft(&g_sc, cross_pc, cross_bytes, 2u, 0, 0) == 1);
    assert(active_count(&g_sc) == 1u);
    uint32_t slot = wafex_cir_pc_hash_find(&g_sc, 1ULL, cross_pc);
    assert(slot != WAFEX_CIR_SIDECAR_SLOT_NONE);
    assert(g_sc.records[slot].has_pfn1 == 1u);
    assert(g_sc.records[slot].pfn0 == 0x1a5ULL && g_sc.records[slot].pfn1 == 0x2b6ULL);

    /* === (f2..f5) Cross-page negative: page 2 unmapped, writable, NX, byte-flipped === */
    for (int mode = 0; mode < 4; ++mode) {
        init_cross();
        if (mode == 0) g_ctx.p1_unmapped = 1;
        if (mode == 1) g_ctx.p1_writable = 1;
        if (mode == 2) g_ctx.p1_noexec = 1;
        if (mode == 3) g_ctx.p1_bad_byte = 1;
        assert(WafexCirSidecarStageDraft(&g_sc, cross_pc, 2u, cir3, 40u) == 1);
        assert(WafexCirSidecarConsumeDeferredDraft(&g_sc, cross_pc, cross_bytes, 2u, 0, 0) == 0);
        assert(active_count(&g_sc) == 0u && g_sc.stats.draft_rejected_auth == 1u);
    }

    /* === (g) uint64_t overflow PC rejected cleanly (no UBSan wrap!) === */
    init_cross();
    build_cir3_hdr(cir3, UINT64_MAX, 1u);
    assert(WafexCirSidecarRegisterRecordEx(&g_sc, UINT64_MAX, cross_bytes, 2u, cir3, 40u, WAFEX_CIR_SRC_REAL_FEX_IR) == 0);
    assert(active_count(&g_sc) == 0u && g_sc.stats.auth_rejects >= 1u);

    /* === (h) Stale draft overwritten by second StageDraft === */
    init_cross();
    uint8_t cir3_a[40], cir3_b[40];
    build_cir3_hdr(cir3_a, 0x20000010ULL, 1u);
    build_cir3_hdr(cir3_b, 0x20000020ULL, 1u);
    assert(WafexCirSidecarStageDraft(&g_sc, 0x20000010ULL, 1u, cir3_a, 40u) == 1);
    assert(WafexCirSidecarStageDraft(&g_sc, 0x20000020ULL, 1u, cir3_b, 40u) == 1);
    assert(WafexCirSidecarConsumeDeferredDraft(&g_sc, 0x20000020ULL, g_ctx.page0 + 0x20u, 1u, 0, 0) == 1);
    assert(wafex_cir_pc_hash_find(&g_sc, 1ULL, 0x20000010ULL) == WAFEX_CIR_SIDECAR_SLOT_NONE);
    assert(wafex_cir_pc_hash_find(&g_sc, 1ULL, 0x20000020ULL) != WAFEX_CIR_SIDECAR_SLOT_NONE);

    /* === (i) Full table + deferred draft publish -> clean eviction === */
    init_cross();
    for (uint32_t i = 0u; i < WAFEX_CIR_SIDECAR_CAP; ++i) {
        uint64_t p = 0x20000000ULL + i * 2ULL;
        build_cir3_hdr(cir3, p, 1u);
        assert(WafexCirSidecarRegisterRecordEx(&g_sc, p, g_ctx.page0 + i * 2ULL, 1u, cir3, 40u, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    }
    assert(active_count(&g_sc) == WAFEX_CIR_SIDECAR_CAP && g_sc.hash_used == WAFEX_CIR_SIDECAR_CAP);
    /* The fill uses only even PCs. Offset 0x100 would update entry 128
       when the table grows from 32 to 256 slots, bypassing eviction. */
    const uint64_t extra_pc = 0x20000001ULL;
    assert(wafex_cir_pc_hash_find(&g_sc, 1ULL, extra_pc) == WAFEX_CIR_SIDECAR_SLOT_NONE);
    build_cir3_hdr(cir3, extra_pc, 1u);
    assert(WafexCirSidecarStageDraft(&g_sc, extra_pc, 1u, cir3, 40u) == 1);
    assert(WafexCirSidecarConsumeDeferredDraft(&g_sc, extra_pc, g_ctx.page0 + 1u, 1u, 0, 0) == 1);
    assert(active_count(&g_sc) == WAFEX_CIR_SIDECAR_CAP && g_sc.hash_used == WAFEX_CIR_SIDECAR_CAP);
    assert(g_sc.stats.evictions == 1u);
    assert(wafex_cir_pc_hash_find(&g_sc, 1ULL, extra_pc) != WAFEX_CIR_SIDECAR_SLOT_NONE);

    /* === (j) compile_snapshot returning -5 with cir_sc == NULL fails closed immediately === */
    init_cross();
    g_null_sc_compile_calls = 0;
    struct WafexPersistentDispatchHooks hooks = {0};
    hooks.version = WAFEX_PERSISTENT_DISPATCH_HOOKS_VERSION;
    hooks.struct_size = sizeof(hooks);
    hooks.prepare_block = j_prepare;
    hooks.compile_snapshot = j_compile;
    hooks.lookup_block = j_lookup;
    hooks.install_block = j_install;
    hooks.release_block = j_release;
    hooks.release_all = j_release_all;
    hooks.sync_invalidation = j_sync;
    hooks.on_data_cache_flush = j_flush;
    struct WafexRun run = {0};
    run.gpr = g_gpr; run.xmm = g_xmm; run.x87.st = g_st;
    run.pc = 0x20000000ULL; run.budget = 4u; run.retired = 77u;
    run.irq = &g_irq; run.resolve = j_resolve;
    enum WafexStop st = WafexDispatchPersistentInstance(&g_inst, &run, &hooks, 0);
    assert(st == WafexUnsupported);
    assert(g_null_sc_compile_calls == 1);
    assert(run.pc == 0x20000000ULL && run.budget == 4u && run.retired == 77u);

    printf("H3_W352_ADVERSARIAL_SEAM_PASS cross_ok=1 cross_neg=4 overflow_rej=1 stale_overwrite=1 full_evict=1 null_sc_fail_closed=1\n");
    return 0;
}
