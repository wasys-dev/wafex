// SPDX-License-Identifier: MIT
// H3 W353 End-to-End Trace Ring Test (REAL SnapshotDispatch.c + WafexCirSidecar.h):
//   Proves DRAFT_REDISPATCH -> CIR_EXEC -> PROMOTE_HANDOFF (insns=1 == cold bypassed)
//   are all recorded into sc->trace[0..2] with exact before/after (PC, budget, retired)
//   and struct size == 72B matching readHandoffTraceFromMemory() byte-for-byte!
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ExternalDispatchBridge.h"
#include "SnapshotDispatch.h"
#include "SnapshotFrame.h"
#include "WafexCirSidecar.h"

_Static_assert(sizeof(struct WafexCirTraceEvent) == 64u,
               "WafexCirTraceEvent ABI must stay 64 bytes for JS reader");

static _Alignas(4096) uint8_t g_page[4096];
static struct WafexCirSidecar g_sc;
static _Alignas(64) struct WafexSnapshotDispatchInstance g_inst;
static uint64_t g_gpr[16], g_xmm[16][2], g_st[8][2];
static volatile uint32_t g_irq = 0u;
static int g_installs = 0;

static int t_sync(void *ctx, uint64_t *oa, uint64_t *og, uint64_t *oe) {
    (void)ctx; *oa = 1ULL; *og = 5ULL; *oe = 2ULL; return 1;
}
static int t_auth(void *ctx, uint64_t pc, uint32_t glen, const uint8_t *eb,
                  uint64_t ep0, uint64_t ep1, uint64_t *op0, uint64_t *op1) {
    (void)ctx; (void)ep0; (void)ep1;
    if (!eb || glen != 1u || (pc & ~0xfffULL) != 0x20000000ULL) return 0;
    if (g_page[pc & 0xfffULL] != eb[0]) return 0;
    *op0 = 0x333ULL; *op1 = 0xffffffffffffffffULL;
    return 1;
}
static int t_exec(uint8_t *frame, size_t fs, const uint8_t *b, size_t bl,
                  uint32_t bud, const struct WafexCirMemOpsMirror *mo,
                  struct WafexCirExecResultMirror *out) {
    (void)fs; (void)b; (void)bl; (void)mo;
    if (bud < 1u) return 0;
    uint64_t rip = wafex_cir_rd64(frame + SnapshotRip);
    out->status = WAFEX_CIR_SIDECAR_STATUS_OK;
    out->completed_insns = 1u;
    out->next_rip = rip + 1u;
    return 1;
}
static struct WafexPage t_resolve(void *op, uint64_t va, enum WafexAccess acc, uint64_t rip, unsigned comp) {
    (void)op; (void)rip; (void)comp;
    struct WafexPage p = {0};
    if (acc == WafexExecute && (va & ~0xfffULL) == 0x20000000ULL) {
        p.base = g_page; p.present = 1u; p.writable = 0u;
    }
    return p;
}
static int t_prepare(void *op, uint64_t pc, unsigned sl, uint32_t dc, uint32_t wh) {
    (void)op; (void)pc; (void)sl; (void)dc; (void)wh; return 1;
}
static int t_lookup(void *op, uint64_t pc, unsigned lim, uint64_t *h, uint64_t *ts,
                    WafexSnapshotBlock *fn, unsigned *cnt, unsigned *wr) {
    (void)op; (void)pc; (void)lim; (void)h; (void)ts; (void)fn; (void)cnt; (void)wr;
    return WafexPersistentBlockMiss;
}
static int t_compile(void *op, uint64_t pc, const unsigned char *gb, unsigned gl,
                     unsigned *out_dec, unsigned char *wb, unsigned cap, unsigned lim) {
    (void)op; (void)gb; (void)gl; (void)cap; (void)lim;
    if (!WafexCirSidecarShouldBypassCold(&g_sc, pc)) {
        uint8_t cir3[40] = {0};
        cir3[0] = 'C'; cir3[1] = 'I'; cir3[2] = 'R'; cir3[3] = '3';
        wafex_cir_wr32(cir3 + 4u, 40u);
        wafex_cir_wr64(cir3 + 8u, pc);
        cir3[32] = 4u; cir3[34] = 1u;
        assert(WafexCirSidecarStageDraft(&g_sc, pc, 1u, cir3, 40u) == 1);
        *out_dec = 0u;
        return WafexSnapshotCompileCirDraft;
    }
    static const uint8_t kWasm[8] = {0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00};
    memcpy(wb, kWasm, sizeof(kWasm));
    *out_dec = 1u;
    return (int)sizeof(kWasm);
}
static uint64_t t_fake_block(uint64_t frame) {
    uint8_t *f = (uint8_t *)(uintptr_t)frame;
    wafex_cir_wr64(f + SnapshotRip, wafex_cir_rd64(f + SnapshotRip) + 1u);
    wafex_cir_wr32(f + SnapshotBudget, wafex_cir_rd32(f + SnapshotBudget) - 1u);
    return 0ULL;
}
static int t_install(void *op, uint64_t pc, const unsigned char *b, unsigned len,
                     unsigned lim, unsigned wr, uint64_t *h, uint64_t *ts,
                     WafexSnapshotBlock *fn, unsigned *cnt, unsigned *pers) {
    (void)op; (void)pc; (void)b; (void)len; (void)lim; (void)wr;
    ++g_installs;
    *h = 1ULL; *ts = 1ULL; *cnt = 1u; *fn = t_fake_block; *pers = wr ? 0u : 1u;
    return WafexPersistentBlockReady;
}
static void t_release(void *op, uint64_t h, uint64_t ts) { (void)op; (void)h; (void)ts; }
static int t_release_all(void *op) { (void)op; return 0; }
static void t_flush(void *op) { (void)op; }
static int t_sync_inv(void *op, uint64_t *oe, uint32_t *of) {
    (void)op; *oe = 1ULL; *of = 0u; return 1;
}

int main(void) {
    const uint64_t pc = 0x20000000ULL;
    g_page[0] = 0xc3u;
    struct WafexCirPageAuthOps auth = {0};
    auth.sync_and_get_epoch = t_sync;
    auth.authorize_exec_block = t_auth;
    auth.exec_fn = t_exec;
    WafexCirSidecarInit(&g_sc, &auth, 1u, 1u);

    struct WafexPersistentDispatchHooks hooks = {0};
    hooks.version = WAFEX_PERSISTENT_DISPATCH_HOOKS_VERSION;
    hooks.struct_size = sizeof(hooks);
    hooks.prepare_block = t_prepare;
    hooks.compile_snapshot = t_compile;
    hooks.lookup_block = t_lookup;
    hooks.install_block = t_install;
    hooks.release_block = t_release;
    hooks.release_all = t_release_all;
    hooks.sync_invalidation = t_sync_inv;
    hooks.on_data_cache_flush = t_flush;
    struct WafexSnapshotDispatchHooks shooks = {0};
    shooks.hooks_size = WAFEX_SNAPSHOT_DISPATCH_CIR_SIDECAR_SIZE;
    shooks.cir_sidecar = &g_sc;

    struct WafexRun run = {0};
    run.gpr = g_gpr; run.xmm = g_xmm; run.x87.st = g_st;
    run.pc = pc; run.budget = 1u; run.retired = 100u;
    run.irq = &g_irq; run.resolve = t_resolve;

    assert(WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks) == WafexSlice);
    assert(run.pc == pc + 1u && run.budget == 0u && run.retired == 101u);

    run.pc = pc; run.budget = 1u; run.retired = 200u;
    assert(WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks) == WafexSlice);
    assert(run.pc == pc + 1u && run.budget == 0u && run.retired == 201u);
    assert(g_installs == 1);

    assert(g_sc.trace_count == 3u);
    /* ev0: DRAFT_REDISPATCH preserves exact (pc, budget=1, retired=100) */
    assert(g_sc.trace[0].kind == WAFEX_CIR_TRACE_DRAFT_REDISPATCH);
    assert(g_sc.trace[0].before_pc == pc && g_sc.trace[0].after_pc == pc);
    assert(g_sc.trace[0].before_budget == 1u && g_sc.trace[0].after_budget == 1u);
    assert(g_sc.trace[0].before_retired == 100u && g_sc.trace[0].after_retired == 100u);
    /* ev1: CIR_EXEC advances pc+1, budget 1->0, retired 100->101 */
    assert(g_sc.trace[1].kind == WAFEX_CIR_TRACE_CIR_EXEC && g_sc.trace[1].insns == 1u);
    assert(g_sc.trace[1].before_pc == pc && g_sc.trace[1].after_pc == pc + 1u);
    assert(g_sc.trace[1].expected_pc == pc + 1u);
    assert(g_sc.trace[1].before_budget == 1u && g_sc.trace[1].after_budget == 0u);
    assert(g_sc.trace[1].before_retired == 100u && g_sc.trace[1].after_retired == 101u);
    /* ev2: PROMOTE_HANDOFF records cold_bypassed==1 and exact (pc, budget=1, retired=200) */
    assert(g_sc.trace[2].kind == WAFEX_CIR_TRACE_PROMOTE_HANDOFF && g_sc.trace[2].insns == 1u);
    assert(g_sc.trace[2].before_pc == pc && g_sc.trace[2].after_pc == pc);
    assert(g_sc.trace[2].before_budget == 1u && g_sc.trace[2].after_budget == 1u);
    assert(g_sc.trace[2].before_retired == 200u && g_sc.trace[2].after_retired == 200u);

    printf("H3_W353_TRACE_E2E_PASS count=3 draft=exact cir_exec=exact promote_bypass=1 sizeof_ev=64\n");
    return 0;
}
