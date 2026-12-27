// SPDX-License-Identifier: MIT
// H3 W378 unit test (WafexCirSidecar.h audit fixes):
//   1. Cross-ASID WafexCirSidecarNoteJitInstalled isolation:
//      - ASID B installing at shared VA PC must NOT promote ASID A or clear A's
//        pending_promote / force_jit_retry guards.
//      - Fail closed when sync_and_get_epoch returns 0 or live_asid == 0.
//   2. 16-bit guest_insns validation in StageDraft & RegisterRecordEx
//      (rejects 0x0101 = 257 instead of truncating to low byte 0x01).
//   3. Strict CIR4 hdr_flags == WAFEX_CIR4_HDR_FLAG_SAFE_PRED (0x01) parity
//      with ColdIR2BExecute (rejects 0x00, 0x03, 0x81).
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "SnapshotDispatch.h"
#include "SnapshotFrame.h"
#include "ColdIR2BExecute.h"
#include "WafexCirSidecar.h"

struct W378AuthCtx {
    uint64_t asid;
    uint64_t code_gen;
    uint64_t link_epoch;
    int force_sync_fail;
    int force_exec_fail;
};

static struct W378AuthCtx g_auth;
static struct WafexCirSidecar g_sc;
static uint8_t g_guest[4] = { 0x90u, 0x90u, 0x90u, 0x90u };
static uint8_t g_frame[SnapshotFrameSize];
static uint64_t g_gpr[16], g_xmm[16][2], g_st[8][2];
static volatile uint32_t g_irq = 0u;
static uint64_t g_exec_next_rip = 0ULL;

static int w378_sync(void *ctx, uint64_t *oa, uint64_t *og, uint64_t *oe) {
    struct W378AuthCtx *a = (struct W378AuthCtx *)ctx;
    if (a->force_sync_fail) return 0;
    *oa = a->asid;
    *og = a->code_gen;
    *oe = a->link_epoch;
    return 1;
}

static int w378_auth(void *ctx, uint64_t pc, uint32_t glen,
                     const uint8_t *expected_bytes,
                     uint64_t exp_p0, uint64_t exp_p1,
                     uint64_t *out_p0, uint64_t *out_p1) {
    (void)expected_bytes;
    (void)exp_p0;
    (void)exp_p1;
    struct W378AuthCtx *a = (struct W378AuthCtx *)ctx;
    if (glen == 0u || (uint64_t)(glen - 1u) > UINT64_MAX - pc) return 0;
    *out_p0 = (pc >> 12) + 0x100ULL + a->asid;
    *out_p1 = 0xffffffffffffffffULL;
    return 1;
}

static int w378_exec(uint8_t *frame, size_t frame_size,
                     const uint8_t *buf, size_t buf_len,
                     uint32_t budget,
                     const struct WafexCirMemOpsMirror *mem_ops,
                     struct WafexCirExecResultMirror *out_result) {
    (void)frame;
    (void)frame_size;
    (void)buf;
    (void)buf_len;
    (void)budget;
    (void)mem_ops;
    if (g_auth.force_exec_fail) {
        out_result->status = 1u;
        out_result->completed_insns = 0u;
        out_result->next_rip = 0ULL;
        out_result->taken = 0u;
        out_result->committed_store = 0u;
        return 0;
    }
    out_result->status = WAFEX_CIR_SIDECAR_STATUS_OK;
    out_result->completed_insns = 1u;
    out_result->next_rip = g_exec_next_rip;
    out_result->taken = 0u;
    out_result->committed_store = 0u;
    return 1;
}

static void wr_u16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void wr_u32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void wr_u64(uint8_t *p, uint64_t v) {
    wr_u32(p, (uint32_t)(v & 0xffffffffULL));
    wr_u32(p + 4, (uint32_t)(v >> 32));
}

static void build_cir3(uint8_t out[40], uint64_t pc, uint16_t guest_insns) {
    memset(out, 0, 40u);
    out[0] = 'C'; out[1] = 'I'; out[2] = 'R'; out[3] = '3';
    wr_u32(out + 4, 40u);
    wr_u64(out + 8, pc);
    wr_u64(out + 16, pc + 1ULL);
    wr_u16(out + 34, guest_insns);
}

static void build_cir4(uint8_t out[48], uint64_t pc, uint8_t hdr_flags) {
    memset(out, 0, 48u);
    out[0] = 'C'; out[1] = 'I'; out[2] = 'R'; out[3] = '4';
    wr_u32(out + 4, 48u);
    wr_u64(out + 8, pc);
    out[16] = 1u;
    out[17] = 1u;
    out[18] = hdr_flags;
}

static void reset_sc(uint32_t promote_threshold) {
    memset(&g_auth, 0, sizeof(g_auth));
    g_auth.asid = 1ULL;
    g_auth.code_gen = 1ULL;
    g_auth.link_epoch = 1ULL;
    memset(g_frame, 0, sizeof(g_frame));
    struct WafexCirPageAuthOps auth = {0};
    auth.ctx = &g_auth;
    auth.sync_and_get_epoch = w378_sync;
    auth.authorize_exec_block = w378_auth;
    auth.exec_fn = w378_exec;
    WafexCirSidecarInit(&g_sc, &auth, 1u, promote_threshold);
}

int main(void) {
    const uint64_t shared_pc = 0x401000ULL;
    const uint64_t retry_pc = 0x402000ULL;
    const uint64_t bad_pc = 0x403000ULL;
    const uint64_t cir4_pc = 0x404000ULL;
    uint8_t blob3[40];
    uint8_t blob4[48];

    /* 1a. Cross-ASID NoteJitInstalled must NOT promote ASID 1 on ASID 2 install. */
    reset_sc(1u);
    build_cir3(blob3, shared_pc, 1u);
    g_auth.asid = 1ULL;
    assert(WafexCirSidecarRegisterRecordEx(
               &g_sc, shared_pc, g_guest, 1u, blob3, 40u, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    g_auth.asid = 2ULL;
    assert(WafexCirSidecarRegisterRecordEx(
               &g_sc, shared_pc, g_guest, 1u, blob3, 40u, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    const uint32_t slot1 = wafex_cir_pc_hash_find(&g_sc, 1ULL, shared_pc);
    const uint32_t slot2 = wafex_cir_pc_hash_find(&g_sc, 2ULL, shared_pc);
    assert(slot1 != WAFEX_CIR_SIDECAR_SLOT_NONE && slot2 != WAFEX_CIR_SIDECAR_SLOT_NONE);

    g_auth.asid = 1ULL;
    g_exec_next_rip = shared_pc + 1ULL;
    struct WafexRun run = {0};
    run.gpr = g_gpr;
    run.xmm = g_xmm;
    run.x87.st = g_st;
    run.irq = &g_irq;
    run.pc = shared_pc;
    run.budget = 8u;
    enum WafexStop st = WafexSlice;
    assert(WafexCirSidecarTryExec(&g_sc, g_frame, sizeof(g_frame), &run, g_guest, 1u, &st) ==
           WAFEX_CIR_STEP_EXECUTED);
    run.pc = shared_pc;
    run.budget = 8u;
    assert(WafexCirSidecarTryExec(&g_sc, g_frame, sizeof(g_frame), &run, g_guest, 1u, &st) ==
           WAFEX_CIR_STEP_FALLBACK_JIT);
    assert(g_sc.pending_promote_valid == 1u && g_sc.pending_promote_asid == 1ULL);

    /* Fail closed when sync_and_get_epoch fails or returns asid == 0. */
    g_auth.force_sync_fail = 1;
    assert(WafexCirSidecarNoteJitInstalled(&g_sc, shared_pc) == 0);
    assert(g_sc.pending_promote_valid == 1u && g_sc.records[slot1].promoted == 0u);
    g_auth.force_sync_fail = 0;
    g_auth.asid = 0ULL;
    assert(WafexCirSidecarNoteJitInstalled(&g_sc, shared_pc) == 0);
    assert(g_sc.pending_promote_valid == 1u && g_sc.records[slot1].promoted == 0u);

    /* ASID 2 installing at shared_pc must leave ASID 1 pending_promote intact. */
    g_auth.asid = 2ULL;
    assert(WafexCirSidecarNoteJitInstalled(&g_sc, shared_pc) == 0);
    assert(g_sc.pending_promote_valid == 1u && g_sc.pending_promote_asid == 1ULL);
    assert(g_sc.records[slot1].promoted == 0u && g_sc.records[slot2].promoted == 0u);
    assert(g_sc.stats.promoted_entries == 0u);

    /* ASID 1 installing at shared_pc promotes ONLY ASID 1. */
    g_auth.asid = 1ULL;
    assert(WafexCirSidecarNoteJitInstalled(&g_sc, shared_pc) == 1);
    assert(g_sc.pending_promote_valid == 0u);
    assert(g_sc.records[slot1].promoted == 1u && g_sc.records[slot2].promoted == 0u);
    assert(g_sc.stats.promoted_entries == 1u);

    /* 1b. Cross-ASID NoteJitInstalled must NOT clear ASID 1 force_jit_retry. */
    build_cir3(blob3, retry_pc, 1u);
    g_auth.asid = 1ULL;
    assert(WafexCirSidecarRegisterRecordEx(
               &g_sc, retry_pc, g_guest, 1u, blob3, 40u, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    g_auth.force_exec_fail = 1;
    run.pc = retry_pc;
    run.budget = 8u;
    assert(WafexCirSidecarTryExec(&g_sc, g_frame, sizeof(g_frame), &run, g_guest, 1u, &st) ==
           WAFEX_CIR_STEP_FALLBACK_JIT);
    g_auth.force_exec_fail = 0;
    assert(g_sc.force_jit_retry_valid == 1u && g_sc.force_jit_retry_asid == 1ULL);
    g_auth.asid = 2ULL;
    assert(WafexCirSidecarNoteJitInstalled(&g_sc, retry_pc) == 0);
    assert(g_sc.force_jit_retry_valid == 1u && g_sc.force_jit_retry_asid == 1ULL);
    g_auth.asid = 1ULL;
    assert(WafexCirSidecarNoteJitInstalled(&g_sc, retry_pc) == 0);
    assert(g_sc.force_jit_retry_valid == 0u);

    /* 2. Full 16-bit guest_insns check (0x0101 = 257 must fail, 0x0001 must pass). */
    build_cir3(blob3, bad_pc, 0x0101u);
    assert(WafexCirSidecarStageDraft(&g_sc, bad_pc, 1u, blob3, 40u) == 0);
    assert(WafexCirSidecarRegisterRecordEx(
               &g_sc, bad_pc, g_guest, 1u, blob3, 40u, WAFEX_CIR_SRC_REAL_FEX_IR) == 0);
    build_cir3(blob3, bad_pc, 0x0001u);
    assert(WafexCirSidecarStageDraft(&g_sc, bad_pc, 1u, blob3, 40u) == 1);
    WafexCirSidecarDiscardDraft(&g_sc);
    assert(WafexCirSidecarRegisterRecordEx(
               &g_sc, bad_pc, g_guest, 1u, blob3, 40u, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);

    /* 3. Strict CIR4 hdr_flags == WAFEX_CIR4_HDR_FLAG_SAFE_PRED (0x01). */
    build_cir4(blob4, cir4_pc, 0x00u);
    assert(WafexCirSidecarRegisterCir4Ex(
               &g_sc, cir4_pc, g_guest, 1u, blob4, 48u, 1u, WAFEX_CIR_SRC_REAL_FEX_IR) == 0);
    build_cir4(blob4, cir4_pc, 0x03u);
    assert(WafexCirSidecarRegisterCir4Ex(
               &g_sc, cir4_pc, g_guest, 1u, blob4, 48u, 1u, WAFEX_CIR_SRC_REAL_FEX_IR) == 0);
    build_cir4(blob4, cir4_pc, 0x81u);
    assert(WafexCirSidecarRegisterCir4Ex(
               &g_sc, cir4_pc, g_guest, 1u, blob4, 48u, 1u, WAFEX_CIR_SRC_REAL_FEX_IR) == 0);
    build_cir4(blob4, cir4_pc, WAFEX_CIR4_HDR_FLAG_SAFE_PRED);
    assert(WafexCirSidecarRegisterCir4Ex(
               &g_sc, cir4_pc, g_guest, 1u, blob4, 48u, 1u, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);

    printf("H3_W378_SIDECAR_AUDIT_PASS cross_asid_promote=1 cross_asid_retry=1 rd16_guest_insns=1 cir4_strict_flags=1\n");
    return 0;
}
