// SPDX-License-Identifier: MIT
// H3 W390 dispatcher & sidecar soundness test (auto-linked with execute.o + dispatch.o by run.sh):
//   1. run.budget == 0 on entry executes zero CIR / JIT steps and does not underflow.
//   2. run.irq != NULL && *run.irq != 0 returns WafexInterrupted without running CIR;
//      run.irq != NULL && *run.irq == 0 executes CIR normally (pointer vs value check).
//   3. TF (RFLAGS.TF == 1 via run->flags AND live frame[SnapshotFlags + 8] == 1) bypasses CIR.
//   4. WAFEX_CIR_STEP_FATAL (ROLLBACK_FAILED = 27u) returns WafexUnsupported, runs unified
//      register/flag writeback, calls release_all, and never invokes JIT.
//   5. Partial CIR execution (retired > 0) transitioning to JIT on the next PC preserves
//      gpr, xmm, flags (CF/PF/AF/ZF/SF/DF/OF), pc, budget, retired, and blocks bit-for-bit.
//   6. Promotion handoff + cross-ASID WafexCirSidecarShouldBypassCold isolation.
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "SnapshotDispatch.h"
#include "ExternalDispatchBridge.h"
#include "SnapshotFrame.h"
#include "ColdIR2BExecute.h"
#include "WafexCirSidecar.h"

static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void wr64(uint8_t *p, uint64_t v) { wr32(p, (uint32_t)v); wr32(p + 4u, (uint32_t)(v >> 32)); }
static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4u) << 32); }

static uint8_t g_code_page[4096] __attribute__((aligned(4096)));
static struct WafexSnapshotDispatchInstance g_inst;
static struct WafexCirSidecar g_sc;
static uint64_t g_gpr[16], g_xmm[16][2], g_st[8][2];
static volatile uint32_t g_irq = 0u;
static uint64_t g_asid = 1ULL, g_gen = 1ULL, g_epoch = 1ULL;
static uint32_t g_exec_calls = 0u, g_jit_calls = 0u, g_release_all_calls = 0u;
static uint32_t g_force_rollback_fail = 0u;
static uint64_t g_exec_pc_step = 2ULL;
static uint64_t g_jit_seen_pc = 0ULL, g_jit_seen_rax = 0ULL, g_jit_seen_xmm0 = 0ULL;
static uint32_t g_jit_seen_nzcv = 0u, g_jit_seen_pf = 0u, g_jit_seen_af = 0u;
static uint8_t g_jit_seen_df = 0u;

static int w390_sync(void *ctx, uint64_t *oa, uint64_t *og, uint64_t *oe) {
    (void)ctx;
    *oa = g_asid; *og = g_gen; *oe = g_epoch;
    return 1;
}
static int w390_auth(void *ctx, uint64_t pc, uint32_t glen, const uint8_t *exp,
                     uint64_t ep0, uint64_t ep1, uint64_t *op0, uint64_t *op1) {
    (void)ctx; (void)exp; (void)ep0; (void)ep1;
    if (glen == 0u || (uint64_t)(glen - 1u) > UINT64_MAX - pc) return 0;
    *op0 = (pc >> 12) + 0x200ULL + g_asid;
    *op1 = 0xffffffffffffffffULL;
    return 1;
}
static int w390_exec(uint8_t *frame, size_t fsz, const uint8_t *buf, size_t blen,
                     uint32_t budget, const struct WafexCirMemOpsMirror *mops,
                     struct WafexCirExecResultMirror *res) {
    (void)fsz; (void)buf; (void)blen; (void)budget; (void)mops;
    ++g_exec_calls;
    if (g_force_rollback_fail) {
        wr64(frame + SnapshotGpr + 0u, 0xfeedfacecafebeefULL);
        res->status = WAFEX_CIR_SIDECAR_STATUS_ROLLBACK_FAILED;
        res->completed_insns = 0u;
        res->committed_store = 0u;
        return 0;
    }
    const uint64_t pc = rd64(frame + SnapshotRip);
    wr64(frame + SnapshotGpr + 0u, 0x1122334455667788ULL);
    wr64(frame + SnapshotXmm + 0u, 0xaabbccddeeff0011ULL);
    /* Set SF=1, ZF=0, CF=1 (bit29=0), OF=1 -> nzcv byte 27 = 0x90. */
    frame[SnapshotFlags + 27u] = 0x90u;
    /* pf_raw=0x10 (pop8(0x11)=2 even -> PF=0), af_raw=0x00 -> AF=((0x10^0x00)>>4)&1 = 1. */
    wr32(frame + SnapshotParity, 0x10u);
    wr32(frame + SnapshotAux, 0x00u);
    frame[SnapshotFlags + 10u] = 0xffu; /* DF=1 */
    res->status = WAFEX_CIR_SIDECAR_STATUS_OK;
    res->completed_insns = 1u;
    res->next_rip = pc + g_exec_pc_step;
    res->taken = 0u;
    res->committed_store = 0u;
    return 1;
}

static struct WafexPage w390_resolve(void *opaque, uint64_t va, enum WafexAccess access,
                                     uint64_t pc, unsigned size) {
    (void)opaque; (void)pc; (void)size;
    struct WafexPage p;
    memset(&p, 0, sizeof(p));
    if (access == WafexExecute && va >= 0x400000ULL && va < 0x401000ULL) {
        p.base = g_code_page;
        p.writable = 0u;
        p.present = 1u;
    }
    return p;
}
static int w390_prepare(void *op, uint64_t pc, unsigned source_len,
                        uint32_t decoded_count, uint32_t writable_hint) {
    (void)op; (void)pc; (void)source_len; (void)decoded_count; (void)writable_hint;
    return 1;
}
static int w390_lookup(void *op, uint64_t pc, unsigned lim, uint64_t *h, uint64_t *s,
                       WafexSnapshotBlock *b, unsigned *c, unsigned *wr) {
    (void)op; (void)pc; (void)lim; (void)h; (void)s; (void)b; (void)c; (void)wr;
    return WafexPersistentBlockMiss;
}
static int w390_compile(void *op, uint64_t pc, const unsigned char *sn, unsigned n,
                        unsigned *dc, unsigned char *out, unsigned cap, unsigned lim) {
    (void)op; (void)pc; (void)sn; (void)n; (void)out; (void)cap; (void)lim;
    *dc = 1u;
    return 1;
}
static uint64_t w390_jit_block(uint64_t state) {
    uint8_t *st = (uint8_t *)(uintptr_t)state;
    ++g_jit_calls;
    g_jit_seen_pc = rd64(st + SnapshotRip);
    g_jit_seen_rax = rd64(st + SnapshotGpr + 0u);
    g_jit_seen_xmm0 = rd64(st + SnapshotXmm + 0u);
    g_jit_seen_nzcv = rd32(st + SnapshotFlags + 24u);
    g_jit_seen_pf = rd32(st + SnapshotParity);
    g_jit_seen_af = rd32(st + SnapshotAux);
    g_jit_seen_df = st[SnapshotFlags + 10u];
    wr64(st + SnapshotRip, g_jit_seen_pc + 2u);
    wr32(st + SnapshotBudget, 0u);
    return 0u;
}
static int w390_install(void *op, uint64_t pc, const unsigned char *bytes, unsigned len,
                        unsigned lim, unsigned wr, uint64_t *h, uint64_t *s,
                        WafexSnapshotBlock *b, unsigned *c, unsigned *pers) {
    (void)op; (void)pc; (void)bytes; (void)len; (void)lim; (void)wr;
    *h = 1ULL; *s = 1ULL; *b = w390_jit_block; *c = 1u; *pers = 1u;
    return WafexPersistentBlockReady;
}
static void w390_release(void *op, uint64_t h, uint64_t s) { (void)op; (void)h; (void)s; }
static int w390_release_all(void *op) { (void)op; ++g_release_all_calls; return 1; }
static int w390_sync_inv(void *op, uint64_t *oe, uint32_t *of) {
    (void)op; *oe = g_epoch; *of = 0u; return 1;
}

static void init_run(struct WafexRun *r, uint64_t pc, uint64_t budget, uint64_t flags) {
    memset(r, 0, sizeof(*r));
    r->opaque = &g_sc;
    r->pc = pc;
    r->budget = budget;
    r->flags = flags;
    r->gpr = g_gpr;
    r->xmm = g_xmm;
    r->x87.st = g_st;
    r->irq = &g_irq;
    r->resolve = w390_resolve;
    memset(g_gpr, 0, sizeof(g_gpr));
    memset(g_xmm, 0, sizeof(g_xmm));
    memset(g_st, 0, sizeof(g_st));
}

static void make_cir3_nop(uint8_t *blob, uint64_t pc) {
    memset(blob, 0, 40u);
    blob[0] = 'C'; blob[1] = 'I'; blob[2] = 'R'; blob[3] = '3';
    wr32(blob + 4u, 40u);
    wr64(blob + 8u, pc);
    wr64(blob + 16u, pc + 2u);
    wr16(blob + 34u, 1u);
}

int main(void) {
    const uint64_t kPcA = 0x400100ULL;
    const uint64_t kPcB = 0x400102ULL;
    uint8_t cir3[40];
    memset(g_code_page, 0x90, sizeof(g_code_page));
    make_cir3_nop(cir3, kPcA);

    struct WafexCirPageAuthOps auth = {0};
    auth.sync_and_get_epoch = w390_sync;
    auth.authorize_exec_block = w390_auth;
    auth.exec_fn = w390_exec;
    WafexCirSidecarInit(&g_sc, &auth, 1u, 2u);
    assert(WafexCirSidecarRegisterRecordEx(&g_sc, kPcA, g_code_page + 0x100u, 2u,
                                           cir3, sizeof(cir3), WAFEX_CIR_SRC_REAL_FEX_IR) == 1);

    struct WafexPersistentDispatchHooks hooks;
    memset(&hooks, 0, sizeof(hooks));
    hooks.version = WAFEX_PERSISTENT_DISPATCH_HOOKS_VERSION;
    hooks.struct_size = WAFEX_PERSISTENT_DISPATCH_HOOKS_V3_BASE_SIZE;
    hooks.opaque = &g_sc;
    hooks.lookup_block = w390_lookup;
    hooks.prepare_block = w390_prepare;
    hooks.compile_snapshot = w390_compile;
    hooks.install_block = w390_install;
    hooks.release_block = w390_release;
    hooks.release_all = w390_release_all;
    hooks.sync_invalidation = w390_sync_inv;

    struct WafexSnapshotDispatchHooks shooks;
    memset(&shooks, 0, sizeof(shooks));
    shooks.hooks_size = WAFEX_SNAPSHOT_DISPATCH_CIR_SIDECAR_SIZE;
    shooks.cir_sidecar = &g_sc;

    struct WafexRun run;
    enum WafexStop stop;

    /* 1. budget == 0: zero CIR / JIT steps, no underflow. */
    init_run(&run, kPcA, 0u, 0ULL);
    stop = WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks);
    assert(stop == WafexSlice && run.budget == 0u && g_exec_calls == 0u && g_jit_calls == 0u);

    /* 2a. irq != NULL && *irq != 0: returns WafexInterrupted with zero CIR / JIT steps. */
    g_irq = 1u;
    init_run(&run, kPcA, 4u, 0ULL);
    stop = WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks);
    assert(stop == WafexInterrupted && run.budget == 4u && g_exec_calls == 0u && g_jit_calls == 0u);
    g_irq = 0u;

    /* 2b. irq != NULL && *irq == 0: executes CIR normally -> transitions cleanly to JIT on kPcB. */
    init_run(&run, kPcA, 2u, 0ULL);
    stop = WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks);
    assert(stop == WafexSlice && g_exec_calls == 1u && g_jit_calls == 1u);
    assert(g_jit_seen_pc == kPcB && g_jit_seen_rax == 0x1122334455667788ULL);
    assert(g_jit_seen_xmm0 == 0xaabbccddeeff0011ULL);
    assert(((g_jit_seen_nzcv >> 24) & 0xffu) == 0x90u && g_jit_seen_pf == 0x10u && g_jit_seen_af == 0x00u && g_jit_seen_df == 0xffu);
    assert(run.pc == kPcB + 2u && run.budget == 0u && run.retired == 2u && run.blocks == 2u);
    assert((run.flags & (1ULL << 7)) != 0u && (run.flags & (1ULL << 6)) == 0u &&
           (run.flags & (1ULL << 0)) != 0u && (run.flags & (1ULL << 11)) != 0u &&
           (run.flags & (1ULL << 4)) != 0u && (run.flags & (1ULL << 10)) != 0u);

    /* 3a. TF == 1 via run->flags bypasses CIR straight to JIT. */
    g_exec_calls = 0u; g_jit_calls = 0u;
    init_run(&run, kPcA, 1u, 0x100ULL);
    stop = WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks);
    assert(stop == WafexSlice && g_exec_calls == 0u && g_jit_calls == 1u);

    /* 3b. Direct TryExec checks live frame[SnapshotFlags + 8] == 1 even when run->flags TF == 0. */
    {
        uint8_t frame[SnapshotFrameSize];
        enum WafexStop cstop = WafexSlice;
        memset(frame, 0, sizeof(frame));
        frame[SnapshotFlags + 8u] = 1u;
        init_run(&run, kPcA, 1u, 0ULL);
        assert(WafexCirSidecarTryExec(&g_sc, frame, sizeof(frame), &run, g_code_page + 0x100u, 2u, &cstop) == WAFEX_CIR_STEP_FALLBACK_JIT);
        assert(g_exec_calls == 0u);
    }

    /* 4. ROLLBACK_FAILED -> WafexUnsupported, unified writeback + release_all, zero JIT calls. */
    g_force_rollback_fail = 1u; g_jit_calls = 0u; g_release_all_calls = 0u;
    init_run(&run, kPcA, 4u, 0ULL);
    stop = WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks);
    assert(stop == WafexUnsupported && g_release_all_calls == 1u && g_jit_calls == 0u);
    assert(run.gpr[0] == 0xfeedfacecafebeefULL && run.budget == 4u && run.retired == 0u);
    g_force_rollback_fail = 0u;

    /* 5. Promotion handoff + cross-ASID ShouldBypassCold isolation. */
    g_exec_calls = 0u; g_jit_calls = 0u;
    init_run(&run, kPcA, 1u, 0ULL);
    stop = WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks); /* hits 1 -> 2 */
    assert(stop == WafexSlice && g_exec_calls == 1u && g_jit_calls == 0u);
    init_run(&run, kPcA, 1u, 0ULL);
    stop = WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks); /* hits==2 -> promote to JIT */
    assert(stop == WafexSlice && g_exec_calls == 1u && g_jit_calls == 1u);
    assert(g_sc.stats.promoted_entries == 1u && run.retired == 1u);

    /* Arm pending_promote for ASID 1 at kPcA; ASID 2 must NOT see bypass after TryExec updates last_live_asid. */
    g_sc.pending_promote_valid = 1u;
    g_sc.pending_promote_asid = 1ULL;
    g_sc.pending_promote_pc = kPcA;
    g_sc.last_live_asid = 1ULL;
    assert(WafexCirSidecarShouldBypassCold(&g_sc, kPcA) == 1);
    g_asid = 2ULL;
    {
        uint8_t frame[SnapshotFrameSize];
        enum WafexStop cstop = WafexSlice;
        memset(frame, 0, sizeof(frame));
        init_run(&run, kPcA, 1u, 0ULL);
        assert(WafexCirSidecarTryExec(&g_sc, frame, sizeof(frame), &run, g_code_page + 0x100u, 2u, &cstop) == WAFEX_CIR_STEP_FALLBACK_JIT);
        assert(WafexCirSidecarShouldBypassCold(&g_sc, kPcA) == 0);
    }

    puts("PASS [H3_W390_CIR_DISPATCH] budget0=ok irq_ptr_val=ok tf_live=ok rollback_fatal=ok cir_to_jit=ok promote_asid_iso=ok");
    return 0;
}
