// SPDX-License-Identifier: MIT
// H3 W363 standalone portable C11 test source for remote CI sanitizer lane.
// Covers:
//   (a) W360 single-copy cir_draft_slot cleanup on malformed magic (incl. CIR4),
//       compile_bypass_cold, flush_all/epoch bump, leaf_pte/ASID/byte auth failure.
//   (b) W353 64-entry WafexCirTraceEvent ring wrap-around linearization (0, 3, 64,
//       65, and 1000 events -> strict monotonic oldest-to-newest order, zero OOB).
//   (c) CIR4 deferred draft fail-closed rejection (0 entries staged, slot=SLOT_NONE).
//
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "SnapshotDispatch.h"
#include "SnapshotFrame.h"
#include "WafexCirSidecar.h"

struct W363Ctx {
    uint64_t asid, gen, epoch;
    int fail_auth;
};

static struct W363Ctx g_ctx;
static struct WafexCirSidecar g_sc;
static struct WafexCirTraceEvent g_linear[WAFEX_CIR_TRACE_CAP];

static int w363_sync(void *ctx, uint64_t *a, uint64_t *g, uint64_t *e) {
    struct W363Ctx *c = (struct W363Ctx *)ctx;
    *a = c->asid; *g = c->gen; *e = c->epoch;
    return 1;
}
static int w363_auth(void *ctx, uint64_t pc, uint32_t glen,
                     const uint8_t *exp, uint64_t ep0, uint64_t ep1,
                     uint64_t *op0, uint64_t *op1) {
    (void)exp; (void)ep0; (void)ep1;
    struct W363Ctx *c = (struct W363Ctx *)ctx;
    if (c->fail_auth || glen == 0u || (uint64_t)(glen - 1u) > UINT64_MAX - pc) return 0;
    *op0 = (pc >> 12) + 0x100ULL;
    *op1 = 0xffffffffffffffffULL;
    return 1;
}

static void mk_cir3(uint8_t *out, uint64_t pc) {
    memset(out, 0, 40);
    out[0] = 'C'; out[1] = 'I'; out[2] = 'R'; out[3] = '3';
    wafex_cir_wr32(out + 4u, 40u);
    wafex_cir_wr64(out + 8u, pc);
    out[32] = 4u; out[34] = 1u;
}

static void mk_cir4(uint8_t *out, uint64_t pc) {
    memset(out, 0, 48);
    out[0] = 'C'; out[1] = 'I'; out[2] = 'R'; out[3] = '4';
    wafex_cir_wr32(out + 4u, 48u);
    wafex_cir_wr64(out + 8u, pc);
    out[16] = 1u; out[17] = 1u; out[18] = WAFEX_CIR4_HDR_FLAG_SAFE_PRED;
}

/* Exact linearization algorithm from H3-w363-cir-deferred-edge-fix.patch. */
static uint32_t linearize_trace(const struct WafexCirSidecar *sc,
                                struct WafexCirTraceEvent *out) {
    const uint32_t raw_cnt = sc->trace_count;
    const uint32_t cnt = (raw_cnt <= WAFEX_CIR_TRACE_CAP) ? raw_cnt : WAFEX_CIR_TRACE_CAP;
    const uint32_t start = (cnt == WAFEX_CIR_TRACE_CAP)
        ? (sc->trace_head & (WAFEX_CIR_TRACE_CAP - 1u))
        : 0u;
    for (uint32_t i = 0u; i < cnt; ++i) {
        out[i] = sc->trace[(start + i) & (WAFEX_CIR_TRACE_CAP - 1u)];
    }
    return cnt;
}

static void reset_sc(void) {
    g_ctx.asid = 1ULL; g_ctx.gen = 1ULL; g_ctx.epoch = 1ULL; g_ctx.fail_auth = 0;
    struct WafexCirPageAuthOps ops = {0};
    ops.ctx = &g_ctx;
    ops.sync_and_get_epoch = w363_sync;
    ops.authorize_exec_block = w363_auth;
    WafexCirSidecarInit(&g_sc, &ops, 1u, 4u);
}

int main(void) {
    const uint8_t gb[1] = {0xc3u};
    uint8_t cir3[40], cir4[48];
    const uint64_t pc = 0x30000000ULL;

    /* (a)+(c): malformed magic, CIR4, bypass_cold, flush, epoch bump, auth fail */
    reset_sc();
    mk_cir3(cir3, pc);
    mk_cir4(cir4, pc);
    assert(g_sc.free_top == WAFEX_CIR_SIDECAR_CAP);

    /* (i) Malformed magic */
    uint8_t bad[40];
    memcpy(bad, cir3, 40);
    bad[0] = 'X';
    assert(WafexCirSidecarStageDraft(&g_sc, pc, 1u, bad, 40u) == 0);
    assert(g_sc.cir_draft_valid == 0u && g_sc.cir_draft_slot == WAFEX_CIR_SIDECAR_SLOT_NONE);
    assert(g_sc.free_top == WAFEX_CIR_SIDECAR_CAP);

    /* (c) CIR4 deferred draft fails closed */
    assert(WafexCirSidecarStageDraft(&g_sc, pc, 1u, cir4, 48u) == 0);
    assert(g_sc.cir_draft_valid == 0u && g_sc.cir_draft_slot == WAFEX_CIR_SIDECAR_SLOT_NONE);
    assert(g_sc.free_top == WAFEX_CIR_SIDECAR_CAP);

    /* (ii) compile_bypass_cold == 1 rejects before touching draft slot */
    g_sc.compile_bypass_cold = 1u;
    assert(WafexCirSidecarStageDraft(&g_sc, pc, 1u, cir3, 40u) == 0);
    assert(g_sc.cir_draft_valid == 0u && g_sc.cir_draft_slot == WAFEX_CIR_SIDECAR_SLOT_NONE);
    g_sc.compile_bypass_cold = 0u;

    /* (iii) Flush & epoch bump clear single-copy draft slot */
    uint32_t dslot = g_sc.free_slots[g_sc.free_top - 1u];
    assert(WafexCirSidecarStageDraft(&g_sc, pc, 1u, cir3, 40u) == 1);
    assert(g_sc.cir_draft_slot == dslot && g_sc.records[dslot].valid == 0u);
    assert(WafexCirSidecarConsumeDeferredDraft(&g_sc, pc, gb, 1u, 1, 0) == 0);
    assert(g_sc.cir_draft_slot == WAFEX_CIR_SIDECAR_SLOT_NONE && g_sc.records[dslot].valid == 0u);
    assert(g_sc.free_top == WAFEX_CIR_SIDECAR_CAP);

    assert(WafexCirSidecarStageDraft(&g_sc, pc, 1u, cir3, 40u) == 1);
    assert(WafexCirSidecarConsumeDeferredDraft(&g_sc, pc, gb, 1u, 0, 1) == 0);
    assert(g_sc.cir_draft_slot == WAFEX_CIR_SIDECAR_SLOT_NONE && g_sc.records[dslot].valid == 0u);
    assert(g_sc.free_top == WAFEX_CIR_SIDECAR_CAP);

    /* (iv) Auth reject leaves slot free and valid=0 */
    assert(WafexCirSidecarStageDraft(&g_sc, pc, 1u, cir3, 40u) == 1);
    g_ctx.fail_auth = 1;
    assert(WafexCirSidecarConsumeDeferredDraft(&g_sc, pc, gb, 1u, 0, 0) == 0);
    g_ctx.fail_auth = 0;
    assert(g_sc.cir_draft_slot == WAFEX_CIR_SIDECAR_SLOT_NONE && g_sc.records[dslot].valid == 0u);
    assert(g_sc.free_top == WAFEX_CIR_SIDECAR_CAP && g_sc.hash_used == 0u);

    /* (b) Trace ring wrap-around linearization: 0, 3, 64, 65, 1000 events */
    const uint32_t totals[] = {0u, 3u, 64u, 65u, 1000u};
    for (size_t t = 0; t < sizeof(totals) / sizeof(totals[0]); ++t) {
        reset_sc();
        const uint32_t total = totals[t];
        for (uint32_t k = 0u; k < total; ++k) {
            wafex_cir_record_trace(&g_sc, WAFEX_CIR_TRACE_CIR_EXEC, 1u,
                                   pc + k + 1ULL, pc + k, pc + k + 1ULL,
                                   1000ULL - k, 999ULL - k,
                                   (uint64_t)k, (uint64_t)k + 1ULL);
        }
        const uint32_t cnt = linearize_trace(&g_sc, g_linear);
        const uint32_t expected_cnt = (total < WAFEX_CIR_TRACE_CAP) ? total : WAFEX_CIR_TRACE_CAP;
        assert(cnt == expected_cnt);
        const uint32_t first_k = (total > WAFEX_CIR_TRACE_CAP) ? (total - WAFEX_CIR_TRACE_CAP) : 0u;
        for (uint32_t i = 0u; i < cnt; ++i) {
            assert(g_linear[i].kind == WAFEX_CIR_TRACE_CIR_EXEC);
            assert(g_linear[i].before_retired == (uint64_t)(first_k + i));
            assert(g_linear[i].after_retired == (uint64_t)(first_k + i + 1u));
            assert(g_linear[i].before_pc == pc + (uint64_t)(first_k + i));
            if (i > 0u) {
                assert(g_linear[i].before_retired == g_linear[i - 1u].after_retired);
            }
        }
    }

    printf("H3_W363_DEFERRED_EDGE_PASS slot_cleanup=1 cir4_fail_closed=1 ring_wrap_totals=5\n");
    return 0;
}
