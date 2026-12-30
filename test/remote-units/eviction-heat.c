// SPDX-License-Identifier: MIT
// Native regression for bounded CIR3 eviction-heat retention and promotion.
#define WAFEX_CIR_SIDECAR_CAP 2u
#define WAFEX_CIR_GHOST_CAP 4u
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "WafexCirSidecar.h"

#define BASE 0x400000ULL
#define PC_A 0x400100ULL
#define PC_B 0x400110ULL
#define PC_C 0x400120ULL
#define PC_D 0x400130ULL
#define LEN 2u

struct Mock {
    uint64_t asid, gen, epoch;
    unsigned auth_ok;
    uint8_t code[4096];
    uint32_t auth_calls;
};
static struct Mock mock;
static struct WafexCirSidecar sidecar;
static uint8_t frame[SnapshotFrameSize];
static uint64_t gpr[16], xmm[16][2], x87[8][2];
static uint32_t exec_calls;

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

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t *p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4u) << 32);
}
static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v) {
    p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); p[2]=(uint8_t)(v>>16); p[3]=(uint8_t)(v>>24);
}
static void wr64(uint8_t *p, uint64_t v) { wr32(p, (uint32_t)v); wr32(p + 4u, (uint32_t)(v >> 32)); }

static int sync_epoch(void *ctx, uint64_t *asid, uint64_t *gen, uint64_t *epoch) {
    struct Mock *m = (struct Mock *)ctx;
    *asid = m->asid; *gen = m->gen; *epoch = m->epoch;
    return 1;
}
static int authorize(void *ctx, uint64_t pc, uint32_t len, const uint8_t *expected,
                     uint64_t expected_pfn0, uint64_t expected_pfn1,
                     uint64_t *out_pfn0, uint64_t *out_pfn1) {
    struct Mock *m = (struct Mock *)ctx;
    ++m->auth_calls;
    if (!m->auth_ok || len == 0u || pc < BASE || pc - BASE + len > sizeof(m->code)) return 0;
    if (expected && memcmp(expected, m->code + (pc - BASE), len) != 0) return 0;
    const uint64_t pfn = (pc >> 12) + 0x700u;
    if (expected_pfn0 && expected_pfn0 != pfn) return 0;
    if (expected_pfn1 && expected_pfn1 != 0xffffffffffffffffULL) return 0;
    *out_pfn0 = pfn;
    *out_pfn1 = 0xffffffffffffffffULL;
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
    result->next_rip = rd64(fr + SnapshotRip) + LEN;
    result->taken = 0u;
    result->committed_store = 0u;
    return 1;
}

static void make_cir3(uint8_t *blob, uint64_t pc) {
    memset(blob, 0, 40u);
    blob[0]='C'; blob[1]='I'; blob[2]='R'; blob[3]='3';
    wr32(blob + 4u, 40u); wr64(blob + 8u, pc); wr64(blob + 16u, pc + LEN);
    wr16(blob + 34u, 1u);
}
static void setup(unsigned ghost_on) {
    memset(&mock, 0, sizeof(mock));
    memset(frame, 0, sizeof(frame));
    memset(gpr, 0, sizeof(gpr)); memset(xmm, 0, sizeof(xmm)); memset(x87, 0, sizeof(x87));
    memset(mock.code, 0x90, sizeof(mock.code));
    mock.asid = 7u; mock.gen = 10u; mock.epoch = 3u; mock.auth_ok = 1u;
    exec_calls = 0u;
    struct WafexCirPageAuthOps auth = {0};
    auth.ctx = &mock;
    auth.sync_and_get_epoch = sync_epoch;
    auth.authorize_exec_block = authorize;
    auth.exec_fn = exec_one;
    WafexCirSidecarInit(&sidecar, &auth, 1u, 3u);
    assert(sidecar.ghost_enabled == 0u);
    if (ghost_on) assert(WafexCirSidecarSetGhostEnabled(&sidecar, 1u) == 1);
}
static int register_block(uint64_t pc, uint32_t len, uint8_t source) {
    uint8_t cir3[40]; make_cir3(cir3, pc);
    return WafexCirSidecarRegisterRecordEx(&sidecar, pc,
        mock.code + (pc - BASE), len, cir3, sizeof(cir3), source);
}
static uint32_t slot_for(uint64_t asid, uint64_t pc) {
    return wafex_cir_pc_hash_find(&sidecar, asid, pc);
}
static void run_block(uint64_t pc, unsigned count) {
    for (unsigned i = 0u; i < count; ++i) {
        memset(frame, 0, sizeof(frame));
        wr64(frame + SnapshotRip, pc);
        struct WafexRun run = {0};
        enum WafexStop stop = WafexSlice;
        run.gpr = gpr; run.xmm = xmm; run.x87.st = x87;
        run.pc = pc; run.budget = 1u;
        assert(WafexCirSidecarTryExec(&sidecar, frame, sizeof(frame), &run,
            mock.code + (pc - BASE), LEN, &stop) == WAFEX_CIR_STEP_EXECUTED);
    }
}
static void evict_pc_with(uint64_t old_pc, uint64_t incoming_pc) {
    const uint32_t slot = slot_for(mock.asid, old_pc);
    assert(slot != WAFEX_CIR_SIDECAR_SLOT_NONE);
    sidecar.clock = slot;
    sidecar.records[slot].clock_ref = 0u;
    assert(register_block(incoming_pc, LEN, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    assert(slot_for(mock.asid, old_pc) == WAFEX_CIR_SIDECAR_SLOT_NONE);
}

int main(void) {
    setup(1u);
    assert(register_block(PC_A, LEN, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    assert(register_block(PC_B, LEN, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    run_block(PC_A, 3u);
    evict_pc_with(PC_A, PC_C);
    assert(sidecar.ghost_count == 1u && sidecar.stats.ghost_evictions_saved == 1u);
    assert(register_block(PC_A, LEN, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    uint32_t slot_a = slot_for(mock.asid, PC_A);
    assert(slot_a != WAFEX_CIR_SIDECAR_SLOT_NONE && sidecar.records[slot_a].hits == 3u);
    assert(sidecar.ghost_count == 0u && sidecar.stats.ghost_inherit_events == 1u &&
           sidecar.stats.ghost_hits_inherited == 3u);
    const uint32_t executed_before_promotion = exec_calls;
    memset(frame, 0, sizeof(frame)); wr64(frame + SnapshotRip, PC_A);
    struct WafexRun run = {0}; enum WafexStop stop = WafexSlice;
    run.gpr = gpr; run.xmm = xmm; run.x87.st = x87; run.pc = PC_A; run.budget = 1u;
    assert(WafexCirSidecarTryExec(&sidecar, frame, sizeof(frame), &run,
        mock.code + (PC_A - BASE), LEN, &stop) == WAFEX_CIR_STEP_FALLBACK_JIT);
    assert(exec_calls == executed_before_promotion && sidecar.pending_promote_valid);
    assert(WafexCirSidecarShouldBypassCold(&sidecar, PC_A) == 1u);
    assert(WafexCirSidecarNoteJitInstalled(&sidecar, PC_A) == 1);
    assert(sidecar.records[slot_a].promoted && sidecar.stats.promoted_entries == 1u);
    evict_pc_with(PC_A, PC_D);
    assert(sidecar.ghost_count == 0u && sidecar.stats.ghost_evictions_saved == 1u);

    // A failed normal authorization cannot consume the ghost heat.
    setup(1u);
    assert(register_block(PC_A, LEN, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    assert(register_block(PC_B, LEN, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    run_block(PC_A, 2u); evict_pc_with(PC_A, PC_C);
    mock.auth_ok = 0u;
    assert(register_block(PC_A, LEN, WAFEX_CIR_SRC_REAL_FEX_IR) == 0);
    assert(sidecar.ghost_count == 1u);
    mock.auth_ok = 1u;
    assert(register_block(PC_A, LEN, WAFEX_CIR_SRC_FIXTURE) == 1);
    assert(sidecar.records[slot_for(mock.asid, PC_A)].hits == 0u && sidecar.ghost_count == 1u);
    assert(register_block(PC_A, LEN, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    assert(sidecar.records[slot_for(mock.asid, PC_A)].hits == 2u && sidecar.ghost_count == 0u);

    // ASID, length, and snapshot digest all participate in the heat key.
    setup(1u);
    assert(register_block(PC_A, LEN, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    assert(register_block(PC_B, LEN, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    run_block(PC_A, 2u); evict_pc_with(PC_A, PC_C);
    mock.asid = 8u;
    assert(register_block(PC_A, LEN, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    assert(sidecar.records[slot_for(mock.asid, PC_A)].hits == 0u && sidecar.ghost_count == 1u);
    mock.asid = 7u;
    assert(register_block(PC_A, LEN + 1u, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    assert(sidecar.records[slot_for(mock.asid, PC_A)].hits == 0u && sidecar.ghost_count == 1u);
    mock.code[PC_A - BASE] ^= 1u;
    assert(register_block(PC_A, LEN, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    assert(sidecar.records[slot_for(mock.asid, PC_A)].hits == 0u && sidecar.ghost_count == 1u);
    mock.code[PC_A - BASE] ^= 1u;
    assert(register_block(PC_A, LEN, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    assert(sidecar.records[slot_for(mock.asid, PC_A)].hits == 2u && sidecar.ghost_count == 0u);

    // Capacity eviction of invalidated/promoted records never creates heat;
    // a sidecar flush clears prior heat, and default-off preserves old behavior.
    setup(1u);
    assert(register_block(PC_A, LEN, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    assert(register_block(PC_B, LEN, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    run_block(PC_A, 2u);
    const uint64_t pfn_a = (PC_A >> 12) + 0x700u;
    assert(WafexCirSidecarInvalidatePfn(&sidecar, pfn_a) == 2u && sidecar.ghost_count == 0u);

    setup(1u);
    assert(register_block(PC_A, LEN, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    assert(register_block(PC_B, LEN, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    run_block(PC_A, 2u); evict_pc_with(PC_A, PC_C);
    assert(sidecar.ghost_count == 1u);
    WafexCirSidecarFlush(&sidecar);
    assert(sidecar.ghost_count == 0u && sidecar.stats.ghost_clears == 1u);

    setup(1u);
    assert(register_block(PC_A, LEN, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    assert(register_block(PC_B, LEN, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    run_block(PC_A, 2u); evict_pc_with(PC_A, PC_C);
    assert(sidecar.ghost_count == 1u);
    assert(WafexCirSidecarSetGhostEnabled(&sidecar, 0u) == 1);
    assert(sidecar.ghost_count == 0u && sidecar.stats.ghost_clears == 1u);

    setup(0u);
    assert(register_block(PC_A, LEN, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    assert(register_block(PC_B, LEN, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    run_block(PC_A, 2u); evict_pc_with(PC_A, PC_C);
    assert(sidecar.ghost_count == 0u && sidecar.stats.ghost_evictions_saved == 0u);

    // The fixed table is bounded and replacement is counted.
    setup(1u);
    struct WafexCirSidecarRecord fake = {0};
    fake.valid = 1u; fake.source_kind = WAFEX_CIR_SRC_REAL_FEX_IR;
    fake.format = WAFEX_CIR_FMT_CIR3; fake.has_guest_bytes = 1u;
    fake.guest_len = LEN; fake.blob_len = 40u; fake.guest_insns = 1u; fake.pfn0 = 1u;
    fake.hits = 1u; fake.asid = mock.asid;
    for (uint32_t i = 0u; i < WAFEX_CIR_GHOST_CAP + 1u; ++i) {
        fake.pc = PC_A + (uint64_t)i * 8u;
        fake.guest_bytes[0] = (uint8_t)i; fake.guest_bytes[1] = 0x90u;
        make_cir3(fake.blob, fake.pc);
        wafex_cir_ghost_remember(&sidecar, &fake);
    }
    assert(sidecar.ghost_count == WAFEX_CIR_GHOST_CAP);
    assert(sidecar.stats.ghost_slot_replacements == 1u);
    puts("PASS CIR_GHOST_PROMOTION_NATIVE");
    return 0;
}
