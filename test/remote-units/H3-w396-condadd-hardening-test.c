// SPDX-License-Identifier: MIT
// H3 W396 unit test:
//   1. WAFEX_CIR3_OP_COND_ADD_NZCV (66u) exact ConditionalFlagOps.cpp + ArithmeticFlags.h
//      semantics (64b carry-out & no-carry, 32b signed overflow, FalseNZCV !C, imm_mode,
//      and negative validation checks with SnapshotRip reset).
//   2. OP_RMIF_NZCV src2=63 accepted vs src2=64 rejected with ERR_BAD_OPERAND.
//   3. WafexCirSidecar eager post-retire detach when sync_and_get_epoch bumps code_gen.
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ColdIR2BExecute.h"
#include "SnapshotFrame.h"
#include "WafexCirSidecar.h"

static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void wr64(uint8_t *p, uint64_t v) { wr32(p, (uint32_t)v); wr32(p + 4u, (uint32_t)(v >> 32)); }

static void emit_rec(uint8_t *buf, size_t idx, uint8_t op, uint8_t w, uint8_t dst,
                     uint8_t src, uint8_t src2, uint8_t fm, uint16_t rsv, uint64_t imm) {
    uint8_t *r = buf + WAFEX_CIR3_HEADER_BYTES + idx * WAFEX_CIR3_RECORD_BYTES;
    r[0] = op; r[1] = w; r[2] = dst; r[3] = src; r[4] = src2; r[5] = fm;
    wr16(r + 6u, rsv); wr64(r + 8u, imm);
}

static size_t init_cir3(uint8_t *buf, uint64_t entry, uint64_t ft, uint32_t recs) {
    const size_t total = WAFEX_CIR3_HEADER_BYTES + recs * WAFEX_CIR3_RECORD_BYTES;
    memset(buf, 0, total);
    buf[0] = 'C'; buf[1] = 'I'; buf[2] = 'R'; buf[3] = '3';
    wr32(buf + 4u, (uint32_t)total);
    wr64(buf + 8u, entry);
    wr64(buf + 16u, ft);
    buf[32] = (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE;
    wr16(buf + 34u, 1u);
    wr32(buf + 36u, recs);
    return total;
}

static uint32_t get_sf(const uint8_t *f) { return (f[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] >> 7) & 1u; }
static uint32_t get_zf(const uint8_t *f) { return (f[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] >> 6) & 1u; }
static uint32_t get_packed_c(const uint8_t *f) { return (f[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] >> 5) & 1u; }
static uint32_t get_of(const uint8_t *f) { return (f[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] >> 4) & 1u; }

struct EagerCtx {
    uint64_t asid, gen, epoch;
};
static struct EagerCtx g_ectx;
static struct WafexCirSidecar g_sc;
static uint8_t g_guest[2] = {0x90u, 0x90u};

static int e_sync(void *ctx, uint64_t *oa, uint64_t *og, uint64_t *oe) {
    struct EagerCtx *c = (struct EagerCtx *)ctx;
    *oa = c->asid; *og = c->gen; *oe = c->epoch;
    return 1;
}
static int e_auth(void *ctx, uint64_t pc, uint32_t glen, const uint8_t *exp,
                  uint64_t ep0, uint64_t ep1, uint64_t *op0, uint64_t *op1) {
    (void)ctx; (void)exp; (void)ep0; (void)ep1;
    if (glen == 0u) return 0;
    *op0 = (pc >> 12) + 0x300ULL;
    *op1 = 0xffffffffffffffffULL;
    return 1;
}
static int e_exec(uint8_t *frame, size_t fsz, const uint8_t *buf, size_t blen,
                  uint32_t budget, const struct WafexCirMemOpsMirror *mops,
                  struct WafexCirExecResultMirror *res) {
    (void)frame; (void)fsz; (void)buf; (void)blen; (void)budget; (void)mops;
    ++g_ectx.gen;
    res->status = WAFEX_CIR_SIDECAR_STATUS_OK;
    res->completed_insns = 1u;
    res->next_rip = 0x405002ULL;
    res->taken = 0u;
    res->committed_store = 0u;
    return 1;
}

int main(void) {
    const uint64_t kEntry = 0x405000ULL;
    uint8_t frame[SnapshotFrameSize];
    uint8_t blob[WAFEX_CIR3_HEADER_BYTES + 2u * WAFEX_CIR3_RECORD_BYTES];
    WafexColdIR2BResult res;

    // 1. OP_COND_ADD_NZCV (66u) TRUE cond (EQ=4): 64-bit UINT64_MAX + 1 -> N=0, Z=1, C_packed=1, V=0.
    size_t len = init_cir3(blob, kEntry, kEntry + 2u, 1u);
    emit_rec(blob, 0u, (uint8_t)WAFEX_CIR3_OP_COND_ADD_NZCV, 8u, 0u, 0u, 1u, 0x40u, 0x0005u, 0u);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 0u, 0xffffffffffffffffULL);
    wr64(frame + SnapshotGpr + 8u, 1ULL);
    frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = 0x40u;
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 1);
    assert(get_sf(frame) == 0u && get_zf(frame) == 1u && get_packed_c(frame) == 1u && get_of(frame) == 0u);

    // 2. TRUE cond: 64-bit 1 + 2 -> N=0, Z=0, C_packed=0, V=0.
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 0u, 1ULL);
    wr64(frame + SnapshotGpr + 8u, 2ULL);
    frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = 0x40u;
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 1);
    assert(get_sf(frame) == 0u && get_zf(frame) == 0u && get_packed_c(frame) == 0u && get_of(frame) == 0u);

    // 3. TRUE cond: 32-bit INT32_MAX + 1 -> N=1, Z=0, C_packed=0, V=1.
    emit_rec(blob, 0u, (uint8_t)WAFEX_CIR3_OP_COND_ADD_NZCV, 4u, 0u, 0u, 1u, 0x40u, 0x0000u, 0u);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 0u, 0x7fffffffULL);
    wr64(frame + SnapshotGpr + 8u, 1ULL);
    frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = 0x40u;
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 1);
    assert(get_sf(frame) == 1u && get_zf(frame) == 0u && get_packed_c(frame) == 0u && get_of(frame) == 1u);

    // 4. FALSE cond (EQ=4, ZF=0): writes FalseNZCV=0x05 (N=0, Z=1, C_packed=0, V=1).
    emit_rec(blob, 0u, (uint8_t)WAFEX_CIR3_OP_COND_ADD_NZCV, 8u, 0u, 0u, 0u, 0x41u, 0x0005u, 1ULL);
    wr64(frame + SnapshotRip, kEntry);
    frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = 0x00u;
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 1);
    assert(get_sf(frame) == 0u && get_zf(frame) == 1u && get_packed_c(frame) == 0u && get_of(frame) == 1u);

    // 5. Negative checks for OP_COND_ADD_NZCV (reset SnapshotRip before each call).
    wr64(frame + SnapshotRip, kEntry);
    emit_rec(blob, 0u, (uint8_t)WAFEX_CIR3_OP_COND_ADD_NZCV, 3u, 0u, 0u, 1u, 0x40u, 0u, 0u);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 0 && res.status == WAFEX_CIR3_ERR_BAD_WIDTH);

    wr64(frame + SnapshotRip, kEntry);
    emit_rec(blob, 0u, (uint8_t)WAFEX_CIR3_OP_COND_ADD_NZCV, 8u, 0u, 0u, 1u, 0x42u, 0u, 0u);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 0 && res.status == WAFEX_CIR3_ERR_BAD_FLAGS_MODE);

    wr64(frame + SnapshotRip, kEntry);
    emit_rec(blob, 0u, (uint8_t)WAFEX_CIR3_OP_COND_ADD_NZCV, 8u, 0u, 0u, 1u, 0xb0u, 0u, 0u);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 0 && res.status == WAFEX_CIR3_ERR_BAD_COND);

    wr64(frame + SnapshotRip, kEntry);
    emit_rec(blob, 0u, (uint8_t)WAFEX_CIR3_OP_COND_ADD_NZCV, 8u, 0u, 0u, 1u, 0x40u, 0x0010u, 0u);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 0 && res.status == WAFEX_CIR3_ERR_BAD_RESERVED);

    wr64(frame + SnapshotRip, kEntry);
    emit_rec(blob, 0u, (uint8_t)WAFEX_CIR3_OP_COND_ADD_NZCV, 8u, 1u, 0u, 1u, 0x40u, 0u, 0u);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 0 && res.status == WAFEX_CIR3_ERR_BAD_OPERAND);

    // 6. OP_RMIF_NZCV src2=63 accepted; src2=64 rejected with ERR_BAD_OPERAND.
    wr64(frame + SnapshotRip, kEntry);
    emit_rec(blob, 0u, (uint8_t)WAFEX_CIR3_OP_RMIF_NZCV, 8u, 0u, 0u, 63u, 0xf1u, 0u, 0x0fULL);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 1);

    wr64(frame + SnapshotRip, kEntry);
    emit_rec(blob, 0u, (uint8_t)WAFEX_CIR3_OP_RMIF_NZCV, 8u, 0u, 0u, 64u, 0xf1u, 0u, 0x0fULL);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 0 && res.status == WAFEX_CIR3_ERR_BAD_SLOT);

    // 7. WafexCirSidecar eager post-retire detach on code_gen bump.
    g_ectx.asid = 1ULL; g_ectx.gen = 1ULL; g_ectx.epoch = 1ULL;
    struct WafexCirPageAuthOps auth = {0};
    auth.ctx = &g_ectx;
    auth.sync_and_get_epoch = e_sync;
    auth.authorize_exec_block = e_auth;
    auth.exec_fn = e_exec;
    WafexCirSidecarInit(&g_sc, &auth, 1u, 4u);
    len = init_cir3(blob, kEntry, kEntry + 2u, 0u);
    assert(WafexCirSidecarRegisterRecordEx(&g_sc, kEntry, g_guest, 2u, blob, (uint32_t)len, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    assert(g_sc.hash_used == 1u);
    uint64_t gpr[16] = {0}, xmm[16][2] = {{0}}, st[8][2] = {{0}};
    volatile uint32_t irq = 0u;
    struct WafexRun run = {0};
    run.gpr = gpr; run.xmm = xmm; run.x87.st = st; run.irq = &irq;
    run.pc = kEntry; run.budget = 4u;
    enum WafexStop cstop = WafexSlice;
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    assert(WafexCirSidecarTryExec(&g_sc, frame, sizeof(frame), &run, g_guest, 2u, &cstop) == WAFEX_CIR_STEP_EXECUTED);
    assert(g_sc.hash_used == 0u && g_sc.stats.invalidated_before_exec == 1u);

    puts("PASS [H3_W396_CONDADD_HARDENING] op66=ok cf_polar_ok=1 rmif_rot64_rej=1 eager_detach=1");
    return 0;
}
