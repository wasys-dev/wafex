// SPDX-License-Identifier: MIT
#define WAFEX_EXPERIMENTAL_CIR_SIDECAR 1
#include "WafexCirSidecar.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

#define GUEST_PC 0x401100ULL
#define GUEST_LEN 2u
#define GUEST_INSNS 3u

struct MockAuth {
    uint64_t asid;
    uint64_t gen;
    uint64_t epoch;
    uint8_t page[4096] __attribute__((aligned(4096)));
};

static struct MockAuth mock;
static struct WafexCirSidecar sidecar;
static uint8_t frame[SnapshotFrameSize];
static uint64_t gpr[16], xmm[16][2], x87[8][2];
static uint32_t mock_completed, mock_status, mock_next, mock_calls;

int WafexColdIR2BExecute(uint8_t *fr, size_t frame_size, const uint8_t *blob,
                         size_t blob_len, uint32_t budget,
                         const WafexColdIRMemOps *mem_ops,
                         WafexColdIR2BResult *result) {
    (void)fr; (void)frame_size; (void)blob; (void)blob_len;
    (void)budget; (void)mem_ops; (void)result;
    return 0;
}

static int sync_epoch(void *ctx, uint64_t *asid, uint64_t *gen, uint64_t *epoch) {
    const struct MockAuth *m = (const struct MockAuth *)ctx;
    *asid = m->asid; *gen = m->gen; *epoch = m->epoch;
    return 1;
}

static int authorize(void *ctx, uint64_t pc, uint32_t len, const uint8_t *expected,
                     uint64_t expected_pfn0, uint64_t expected_pfn1,
                     uint64_t *out_pfn0, uint64_t *out_pfn1) {
    struct MockAuth *m = (struct MockAuth *)ctx;
    if (pc < 0x401000ULL || len == 0u ||
        pc - 0x401000ULL + len > sizeof(m->page)) return 0;
    if (expected && memcmp(expected, m->page + (pc - 0x401000ULL), len) != 0) return 0;
    if (expected_pfn0 && expected_pfn0 != 0x91ULL) return 0;
    if (expected_pfn1 && expected_pfn1 != 0xffffffffffffffffULL) return 0;
    *out_pfn0 = 0x91ULL;
    *out_pfn1 = 0xffffffffffffffffULL;
    return 1;
}

static int mock_exec(uint8_t *fr, size_t frame_size, const uint8_t *blob,
                     size_t blob_len, uint32_t budget,
                     const struct WafexCirMemOpsMirror *mem_ops,
                     struct WafexCirExecResultMirror *result) {
    (void)fr; (void)frame_size; (void)blob; (void)blob_len;
    (void)budget; (void)mem_ops;
    ++mock_calls;
    result->status = mock_status;
    result->completed_insns = mock_completed;
    result->next_rip = GUEST_PC + mock_next;
    result->taken = 0u;
    result->committed_store = 0u;
    return 1;
}

static void put16(uint8_t *p, uint16_t x) {
    p[0] = (uint8_t)x; p[1] = (uint8_t)(x >> 8);
}
static void put32(uint8_t *p, uint32_t x) {
    for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(x >> (8u * i));
}
static void put64(uint8_t *p, uint64_t x) {
    for (unsigned i = 0; i < 8; ++i) p[i] = (uint8_t)(x >> (8u * i));
}

static void make_blob(uint8_t *blob) {
    const uint32_t len = WAFEX_CIR3_HEADER_BYTES + WAFEX_CIR3_RECORD_BYTES;
    memset(blob, 0, len);
    blob[0] = 'C'; blob[1] = 'I'; blob[2] = 'R'; blob[3] = '3';
    put32(blob + 4u, len);
    put64(blob + 8u, GUEST_PC);
    put64(blob + 16u, GUEST_PC + GUEST_LEN);
    put16(blob + 34u, GUEST_INSNS);
    put32(blob + 36u, 1u);
    blob[WAFEX_CIR3_HEADER_BYTES] = WAFEX_CIR3_OP_VEC_ADD_I;
}

static enum WafexCirStepResult try_once(void) {
    struct WafexRun run = {0};
    enum WafexStop stop = WafexSlice;
    run.gpr = gpr; run.xmm = xmm; run.x87.st = x87;
    run.pc = GUEST_PC; run.budget = 8u;
    return WafexCirSidecarTryExec(&sidecar, frame, sizeof(frame), &run,
        &mock.page[GUEST_PC - 0x401000ULL], GUEST_LEN, &stop);
}

static void setup_counted(uint16_t insns, uint32_t len, uint32_t heat, uint32_t threshold) {
    memset(&mock, 0, sizeof(mock));
    memset(frame, 0, sizeof(frame));
    mock.asid = 11u; mock.gen = 19u; mock.epoch = 23u;
    memset(&mock.page[GUEST_PC - 0x401000ULL], 0x90, 8u);
    mock_completed = 0u;
    mock_status = WAFEX_CIR_SIDECAR_STATUS_OK;
    mock_next = GUEST_LEN;
    mock_calls = 0u;
    struct WafexCirPageAuthOps auth = {0};
    auth.ctx = &mock;
    auth.sync_and_get_epoch = sync_epoch;
    auth.authorize_exec_block = authorize;
    auth.exec_fn = mock_exec;
    WafexCirSidecarInit(&sidecar, &auth, 0u, threshold);
    assert(sidecar.instruction_heat == 0u); // default is block visits
    sidecar.instruction_heat = heat;
    sidecar.enabled = 1u; // configure heat before enabling
    assert(WafexCirSidecarSetExecRangeStats(&sidecar, 1u,
                                            GUEST_PC, GUEST_PC + 8u));
    uint8_t blob[WAFEX_CIR3_HEADER_BYTES + WAFEX_CIR3_RECORD_BYTES];
    make_blob(blob);
    put16(blob + 34u, insns);
    put64(blob + 16u, GUEST_PC + len);
    assert(WafexCirSidecarRegisterRecordEx(&sidecar, GUEST_PC,
        &mock.page[GUEST_PC - 0x401000ULL], len, blob, sizeof(blob),
        WAFEX_CIR_SRC_REAL_FEX_IR));
}

static void setup(void) {
    setup_counted(GUEST_INSNS, GUEST_LEN, 0u, 32u);
}

/* The executor reports committed instructions, including a possible early
 * exit. Exercise the real sidecar accounting and promotion handoff. */
static enum WafexCirStepResult counted_step(uint32_t len, uint32_t budget,
                                            struct WafexRun *run) {
    memset(frame, 0, sizeof(frame));
    put64(frame + SnapshotRip, GUEST_PC);
    memset(run, 0, sizeof(*run));
    run->gpr = gpr; run->xmm = xmm; run->x87.st = x87;
    run->pc = GUEST_PC; run->budget = budget; run->retired = 11u;
    mock_next = mock_completed;
    enum WafexStop stop = WafexSlice;
    return WafexCirSidecarTryExec(&sidecar, frame, sizeof(frame), run,
        &mock.page[GUEST_PC - 0x401000ULL], len, &stop);
}

static void test_instruction_heat(void) {
    struct WafexRun run;
    uint32_t slot;

    // Two-instruction blocks accumulate only successful retirement.
    setup_counted(2u, 2u, 1u, 5u);
    slot = wafex_cir_pc_hash_find(&sidecar, mock.asid, GUEST_PC);
    assert(slot != WAFEX_CIR_SIDECAR_SLOT_NONE);
    mock_completed = 2u;
    assert(counted_step(2u, 10u, &run) == WAFEX_CIR_STEP_EXECUTED);
    assert(run.retired == 13u && run.budget == 8u && sidecar.records[slot].hits == 2u);
    assert(sidecar.stats.insns_executed == 2u);

    // A failed executor result must not charge even if it reports a count.
    mock_status = 1u;
    assert(counted_step(2u, 10u, &run) == WAFEX_CIR_STEP_FALLBACK_JIT);
    assert(run.retired == 11u && run.budget == 10u && sidecar.records[slot].hits == 2u);
    assert(sidecar.stats.insns_executed == 2u && !sidecar.pending_promote_valid);
    mock_status = WAFEX_CIR_SIDECAR_STATUS_OK;
    // Consume the one-shot JIT retry, then try an insufficient budget.
    assert(counted_step(2u, 10u, &run) == WAFEX_CIR_STEP_FALLBACK_JIT);
    const uint32_t before_budget = mock_calls;
    assert(counted_step(2u, 1u, &run) == WAFEX_CIR_STEP_FALLBACK_JIT);
    assert(mock_calls == before_budget && run.retired == 11u && run.budget == 1u);
    assert(sidecar.records[slot].hits == 2u && !sidecar.pending_promote_valid);
    assert(counted_step(2u, 10u, &run) == WAFEX_CIR_STEP_FALLBACK_JIT);
    assert(counted_step(2u, 10u, &run) == WAFEX_CIR_STEP_EXECUTED);
    assert(counted_step(2u, 10u, &run) == WAFEX_CIR_STEP_EXECUTED);
    assert(sidecar.records[slot].hits == 6u);
    const uint32_t before_promote = mock_calls;
    assert(counted_step(2u, 10u, &run) == WAFEX_CIR_STEP_FALLBACK_JIT);
    assert(mock_calls == before_promote && sidecar.pending_promote_valid);
    assert(WafexCirSidecarNoteJitInstalled(&sidecar, GUEST_PC) == 1);
    assert(sidecar.records[slot].promoted && sidecar.stats.promoted_entries == 1u);

    // A long block's early exit charges completed_insns, not guest_insns.
    setup_counted(8u, 8u, 1u, 5u);
    slot = wafex_cir_pc_hash_find(&sidecar, mock.asid, GUEST_PC);
    assert(slot != WAFEX_CIR_SIDECAR_SLOT_NONE);
    mock_completed = 3u;
    assert(counted_step(8u, 12u, &run) == WAFEX_CIR_STEP_EXECUTED);
    assert(run.retired == 14u && run.budget == 9u && run.pc == GUEST_PC + 3u);
    assert(sidecar.records[slot].hits == 3u && sidecar.stats.insns_executed == 3u);
    mock_completed = 2u;
    assert(counted_step(8u, 12u, &run) == WAFEX_CIR_STEP_EXECUTED);
    assert(sidecar.records[slot].hits == 5u && sidecar.stats.insns_executed == 5u);
    assert(counted_step(8u, 12u, &run) == WAFEX_CIR_STEP_FALLBACK_JIT);
    assert(sidecar.pending_promote_valid && WafexCirSidecarNoteJitInstalled(&sidecar, GUEST_PC) == 1);

    // Default mode still charges one visit regardless of block length.
    setup_counted(8u, 8u, 0u, 5u);
    slot = wafex_cir_pc_hash_find(&sidecar, mock.asid, GUEST_PC);
    assert(slot != WAFEX_CIR_SIDECAR_SLOT_NONE);
    mock_completed = 8u;
    for (uint32_t visits = 1u; visits <= 5u; ++visits) {
        assert(counted_step(8u, 12u, &run) == WAFEX_CIR_STEP_EXECUTED);
        assert(sidecar.records[slot].hits == visits);
    }
    assert(sidecar.stats.insns_executed == 40u);
    assert(counted_step(8u, 12u, &run) == WAFEX_CIR_STEP_FALLBACK_JIT);
    assert(sidecar.pending_promote_valid);
}

int main(void) {
    setup();
    mock_completed = GUEST_INSNS;
    assert(try_once() == WAFEX_CIR_STEP_EXECUTED);
    assert(sidecar.exec_range_stats.cir3_blocks == 1u);
    assert(sidecar.exec_range_stats.guest_insns == GUEST_INSNS);
    assert(sidecar.exec_range_stats.vector_alu_blocks == 1u);

    setup();
    mock_completed = GUEST_INSNS - 1u;
    assert(try_once() == WAFEX_CIR_STEP_EXECUTED);
    assert(sidecar.exec_range_stats.cir3_blocks == 0u);
    assert(sidecar.exec_range_stats.guest_insns == 0u);
    assert(sidecar.exec_range_stats.vector_alu_blocks == 0u);

    setup();
    mock_completed = GUEST_INSNS;
    sidecar.records[wafex_cir_pc_hash_find(&sidecar, mock.asid, GUEST_PC)].promoted = 1u;
    assert(try_once() == WAFEX_CIR_STEP_FALLBACK_JIT);
    assert(sidecar.exec_range_stats.cir3_blocks == 0u);
    test_instruction_heat();
    puts("CIR committed range and instruction heat PASS");
    return 0;
}
