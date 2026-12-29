// SPDX-License-Identifier: MIT
// Native fail-closed regression for the isolated strict CIR3 rebind patch.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "WafexCirSidecar.h"

#define TEST_PC 0x400100ULL
#define TEST_LEN 2u
#define TEST_PFN0 0x91ULL
#define TEST_PFN1 0x92ULL

struct TestState {
    uint64_t asid, gen, link_epoch, coarse_gen;
    uint64_t pfn0, pfn1;
    uint8_t page[8192] __attribute__((aligned(4096)));
    unsigned allow_rebind;
    unsigned authorize_ok;
    unsigned mutate_gen_during_auth;
    unsigned auth_calls;
};

static struct TestState st;
static struct WafexCirSidecar sc;
static uint8_t frame[SnapshotFrameSize];
static uint64_t gpr[16], xmm[16][2], st_words[8][2];
static unsigned exec_calls;

int WafexColdIR2BExecute(uint8_t *fr, size_t frame_size, const uint8_t *blob,
                         size_t blob_len, uint32_t budget,
                         const WafexColdIRMemOps *mem_ops,
                         WafexColdIR2BResult *result) {
    (void)fr; (void)frame_size; (void)blob; (void)blob_len;
    (void)budget; (void)mem_ops; (void)result;
    return 0;
}

uint32_t WafexColdIR2BValidateCir3(const uint8_t *blob, size_t blob_len,
                                   uint32_t *out_flags) {
    (void)blob; (void)blob_len; (void)out_flags;
    return 1u;
}

int WafexColdIR2BExecuteValidated(uint8_t *fr, size_t frame_size,
                                  const uint8_t *blob, size_t blob_len,
                                  uint32_t budget, uint32_t validated_flags,
                                  const WafexColdIRMemOps *mem_ops,
                                  WafexColdIR2BResult *result) {
    (void)fr; (void)frame_size; (void)blob; (void)blob_len;
    (void)budget; (void)validated_flags; (void)mem_ops; (void)result;
    return 0;
}

static int sync_epoch(void *ctx, uint64_t *asid, uint64_t *gen, uint64_t *link) {
    struct TestState *s = (struct TestState *)ctx;
    *asid = s->asid;
    *gen = s->gen;
    *link = s->link_epoch;
    return 1;
}

static int get_coarse(void *ctx, uint64_t *coarse) {
    struct TestState *s = (struct TestState *)ctx;
    *coarse = s->coarse_gen;
    return 1;
}

static int rebind_allowed(void *ctx) {
    return ((struct TestState *)ctx)->allow_rebind != 0u;
}

static int authorize(void *ctx, uint64_t pc, uint32_t len, const uint8_t *expected,
                     uint64_t expected_pfn0, uint64_t expected_pfn1,
                     uint64_t *out_pfn0, uint64_t *out_pfn1) {
    struct TestState *s = (struct TestState *)ctx;
    ++s->auth_calls;
    if (!s->authorize_ok || len == 0u || pc < TEST_PC - 0x100u ||
        (pc + (uint64_t)len > TEST_PC - 0x100u + sizeof(s->page))) return 0;
    const uint64_t page0 = pc & ~0xfffULL;
    const uint64_t page1 = (pc + (uint64_t)(len - 1u)) & ~0xfffULL;
    const uint64_t pfn0 = page0 == ((TEST_PC - 0x100u) & ~0xfffULL) ? s->pfn0 : s->pfn1;
    const uint64_t pfn1 = page1 == page0 ? 0xffffffffffffffffULL : s->pfn1;
    if (expected_pfn0 && expected_pfn0 != pfn0) return 0;
    if (expected_pfn1 && expected_pfn1 != 0xffffffffffffffffULL && expected_pfn1 != pfn1) return 0;
    if (expected && memcmp(expected, s->page + (pc - (TEST_PC - 0x100u)), len) != 0) return 0;
    *out_pfn0 = pfn0;
    *out_pfn1 = pfn1;
    if (s->mutate_gen_during_auth) ++s->gen;
    return 1;
}

static int exec_one(uint8_t *fr, size_t frame_size, const uint8_t *blob,
                    size_t blob_len, uint32_t budget,
                    const struct WafexCirMemOpsMirror *mem_ops,
                    struct WafexCirExecResultMirror *result) {
    (void)frame_size; (void)blob; (void)blob_len; (void)budget; (void)mem_ops;
    ++exec_calls;
    result->status = WAFEX_CIR_SIDECAR_STATUS_OK;
    result->completed_insns = 1u;
    result->next_rip = TEST_PC + TEST_LEN;
    result->taken = 0u;
    result->committed_store = 0u;
    (void)fr;
    return 1;
}

static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v) {
    p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); p[2]=(uint8_t)(v>>16); p[3]=(uint8_t)(v>>24);
}
static void wr64(uint8_t *p, uint64_t v) { wr32(p, (uint32_t)v); wr32(p + 4u, (uint32_t)(v >> 32)); }

static void make_cir3(uint8_t *blob, uint64_t pc) {
    memset(blob, 0, 40u);
    blob[0]='C'; blob[1]='I'; blob[2]='R'; blob[3]='3';
    wr32(blob + 4u, 40u);
    wr64(blob + 8u, pc);
    wr64(blob + 16u, pc + TEST_LEN);
    wr16(blob + 34u, 1u);
}

static void setup(uint64_t pc, uint32_t len, unsigned real_source, unsigned enable) {
    memset(&st, 0, sizeof(st));
    memset(frame, 0, sizeof(frame));
    memset(gpr, 0, sizeof(gpr));
    memset(xmm, 0, sizeof(xmm));
    memset(st_words, 0, sizeof(st_words));
    st.asid = 11u; st.gen = 40u; st.link_epoch = 7u; st.coarse_gen = 90u;
    st.pfn0 = TEST_PFN0; st.pfn1 = TEST_PFN1;
    st.allow_rebind = 1u; st.authorize_ok = 1u;
    for (unsigned i = 0; i < sizeof(st.page); ++i) st.page[i] = (uint8_t)(i * 17u + 3u);

    struct WafexCirPageAuthOps auth = {0};
    auth.ctx = &st;
    auth.sync_and_get_epoch = sync_epoch;
    auth.authorize_exec_block = authorize;
    auth.exec_fn = exec_one;
    auth.get_coarse_code_gen = get_coarse;
    auth.strict_rebind_allowed = rebind_allowed;
    WafexCirSidecarInit(&sc, &auth, 1u, 64u);
    if (enable) assert(WafexCirSidecarSetStrictRebindEnabled(&sc, 1u) == 1);

    uint8_t cir3[40];
    make_cir3(cir3, pc);
    const uint64_t base = TEST_PC - 0x100u;
    assert(WafexCirSidecarRegisterRecordEx(
        &sc, pc, st.page + (pc - base), len, cir3, sizeof(cir3),
        real_source ? WAFEX_CIR_SRC_REAL_FEX_IR : WAFEX_CIR_SRC_FIXTURE) == 1);
}

static enum WafexCirStepResult try_pc(uint64_t pc, uint32_t len) {
    struct WafexRun run = {0};
    enum WafexStop stop = WafexSlice;
    run.gpr = gpr; run.xmm = xmm; run.x87.st = st_words;
    run.pc = pc; run.budget = 1u;
    return WafexCirSidecarTryExec(&sc, frame, sizeof(frame), &run,
                                  st.page + (pc - (TEST_PC - 0x100u)), len, &stop);
}

int main(void) {
    const uint64_t pc = TEST_PC;

    // Positive: precise code_gen and link_epoch can each move while coarse
    // generation, ASID, PFN and every fetched guest byte remain unchanged.
    setup(pc, TEST_LEN, 1u, 1u);
    struct WafexCirSidecarRecord *rec = &sc.records[wafex_cir_pc_hash_find(&sc, st.asid, pc)];
    assert(rec->coarse_code_gen == st.coarse_gen && rec->code_gen == st.gen);
    ++st.gen;
    assert(try_pc(pc, TEST_LEN) == WAFEX_CIR_STEP_EXECUTED);
    assert(rec->code_gen == st.gen && rec->link_epoch == st.link_epoch);
    assert(sc.stats.strict_rebind_successes == 1u && exec_calls == 1u);

    setup(pc, TEST_LEN, 1u, 1u);
    rec = &sc.records[wafex_cir_pc_hash_find(&sc, st.asid, pc)];
    ++st.link_epoch;
    assert(try_pc(pc, TEST_LEN) == WAFEX_CIR_STEP_EXECUTED);
    assert(rec->link_epoch == st.link_epoch && sc.stats.strict_rebind_successes == 1u);

    // Negative: coarse flush, bytes, PTE authorization, PFN, and epoch race.
    setup(pc, TEST_LEN, 1u, 1u); ++st.gen; ++st.coarse_gen;
    assert(try_pc(pc, TEST_LEN) == WAFEX_CIR_STEP_FALLBACK_JIT);
    assert(sc.stats.strict_rebind_successes == 0u && exec_calls == 2u && sc.stats.auth_rejects == 1u);

    setup(pc, TEST_LEN, 1u, 1u); ++st.gen; st.page[pc - (TEST_PC - 0x100u)] ^= 0x80u;
    assert(try_pc(pc, TEST_LEN) == WAFEX_CIR_STEP_FALLBACK_JIT);
    assert(sc.stats.strict_rebind_successes == 0u && sc.stats.auth_rejects == 1u);

    setup(pc, TEST_LEN, 1u, 1u); ++st.gen; st.authorize_ok = 0u;
    assert(try_pc(pc, TEST_LEN) == WAFEX_CIR_STEP_FALLBACK_JIT);
    assert(sc.stats.strict_rebind_successes == 0u && sc.stats.auth_rejects == 1u);

    setup(pc, TEST_LEN, 1u, 1u); ++st.gen; st.pfn0++;
    assert(try_pc(pc, TEST_LEN) == WAFEX_CIR_STEP_FALLBACK_JIT);
    assert(sc.stats.strict_rebind_successes == 0u && sc.stats.auth_rejects == 1u);

    setup(pc, TEST_LEN, 1u, 1u); ++st.gen; st.mutate_gen_during_auth = 1u;
    assert(try_pc(pc, TEST_LEN) == WAFEX_CIR_STEP_FALLBACK_JIT);
    assert(sc.stats.strict_rebind_successes == 0u && sc.stats.auth_rejects == 1u);

    // A pending JIT retry is not a barrier to independent, authorized code.
    setup(pc, TEST_LEN, 1u, 1u); ++st.gen;
    sc.force_jit_retry_valid = 1u;
    sc.force_jit_retry_asid = st.asid;
    sc.force_jit_retry_pc = pc + 8u;
    assert(try_pc(pc, TEST_LEN) == WAFEX_CIR_STEP_EXECUTED);
    assert(sc.rebind_unrelated_retry == 1u && sc.force_jit_retry_valid);
    assert(WafexCirSidecarShouldBypassCold(&sc, pc + 8u));
    WafexCirSidecarNoteJitProgress(&sc, pc);
    assert(sc.force_jit_retry_valid);
    ++st.asid;
    WafexCirSidecarNoteJitProgress(&sc, pc + 8u);
    assert(sc.force_jit_retry_valid);
    --st.asid;
    WafexCirSidecarNoteJitProgress(&sc, pc + 8u);
    assert(!sc.force_jit_retry_valid && !sc.force_jit_retry_pc && !sc.force_jit_retry_asid);

    setup(pc, TEST_LEN, 1u, 1u); ++st.gen;
    sc.pending_promote_valid = 1u;
    sc.pending_promote_asid = st.asid;
    sc.pending_promote_pc = pc + 8u;
    assert(try_pc(pc, TEST_LEN) == WAFEX_CIR_STEP_EXECUTED);
    assert(sc.rebind_unrelated_promotion == 1u && sc.pending_promote_valid);
    assert(WafexCirSidecarShouldBypassCold(&sc, pc + 8u));

    setup(pc, TEST_LEN, 1u, 1u); ++st.gen;
    sc.pending_promote_valid = 1u;
    sc.pending_promote_asid = st.asid;
    sc.pending_promote_pc = pc;
    assert(try_pc(pc, TEST_LEN) == WAFEX_CIR_STEP_FALLBACK_JIT);
    assert(sc.stats.strict_rebind_successes == 0u && sc.stats.auth_rejects == 1u);

    // Negative: fixtures, disabled mode, promotion/retry and multi-page records
    // never rebind, even when the bytes and coarse epoch still match.
    setup(pc, TEST_LEN, 0u, 1u); ++st.gen;
    assert(try_pc(pc, TEST_LEN) == WAFEX_CIR_STEP_FALLBACK_JIT);
    assert(sc.stats.strict_rebind_successes == 0u && sc.stats.auth_rejects == 1u);

    setup(pc, TEST_LEN, 1u, 0u); ++st.gen;
    assert(try_pc(pc, TEST_LEN) == WAFEX_CIR_STEP_FALLBACK_JIT);
    assert(sc.stats.strict_rebind_successes == 0u && sc.stats.auth_rejects == 1u);

    setup(pc, TEST_LEN, 1u, 1u); ++st.gen; st.allow_rebind = 0u;
    assert(try_pc(pc, TEST_LEN) == WAFEX_CIR_STEP_FALLBACK_JIT);
    assert(sc.stats.strict_rebind_successes == 0u && sc.stats.auth_rejects == 1u);

    setup(pc, TEST_LEN, 1u, 1u); ++st.gen;
    rec = &sc.records[wafex_cir_pc_hash_find(&sc, st.asid, pc)]; rec->promoted = 1u;
    assert(try_pc(pc, TEST_LEN) == WAFEX_CIR_STEP_FALLBACK_JIT);
    assert(sc.stats.strict_rebind_successes == 0u && sc.stats.auth_rejects == 1u);

    setup(pc, TEST_LEN, 1u, 1u); ++st.gen; sc.force_jit_retry_valid = 1u;
    assert(try_pc(pc, TEST_LEN) == WAFEX_CIR_STEP_FALLBACK_JIT);
    assert(sc.stats.strict_rebind_successes == 0u && sc.stats.auth_rejects == 1u);

    setup(pc, TEST_LEN, 1u, 1u); ++st.gen; sc.pending_promote_valid = 1u;
    assert(try_pc(pc, TEST_LEN) == WAFEX_CIR_STEP_FALLBACK_JIT);
    assert(sc.stats.strict_rebind_successes == 0u && sc.stats.auth_rejects == 1u);

    setup(pc, TEST_LEN, 1u, 1u); ++st.gen; sc.compile_window_open = 1u;
    assert(try_pc(pc, TEST_LEN) == WAFEX_CIR_STEP_FALLBACK_JIT);
    assert(sc.stats.strict_rebind_successes == 0u && sc.stats.auth_rejects == 1u);

    setup(pc, TEST_LEN, 1u, 1u); ++st.gen; sc.jit_busy = 1u;
    assert(try_pc(pc, TEST_LEN) == WAFEX_CIR_STEP_FALLBACK_JIT);
    assert(sc.stats.strict_rebind_successes == 0u && sc.stats.auth_rejects == 1u);

    setup(0x400fffu, 2u, 1u, 1u); ++st.gen;
    assert(try_pc(0x400fffu, 2u) == WAFEX_CIR_STEP_FALLBACK_JIT);
    assert(sc.stats.strict_rebind_successes == 0u && sc.stats.auth_rejects == 1u);

    puts("PASS CIR_STRICT_REBIND_NATIVE");
    return 0;
}
