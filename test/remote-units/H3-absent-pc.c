// SPDX-License-Identifier: MIT
// Native regression for the opt-in cross-ASID negative PC hint.
// Includes the production header, not the remote-unit copy.
#define WAFEX_CIR_SIDECAR_CAP 4u
#include "../../Source/Interface/Core/Dispatcher/WafexCirSidecar.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static struct WafexCirSidecar sc;
static const uint8_t guest[2] = {0x90u, 0x90u};
static uint64_t asid = 1u;
static unsigned auth_calls;
static int allow_auth = 1;

static int sync_epoch(void *ctx, uint64_t *a, uint64_t *g, uint64_t *e) {
    (void)ctx;
    *a = asid; *g = 7u; *e = 8u;
    return 1;
}
static int coarse(void *ctx, uint64_t *g) {
    (void)ctx; *g = 9u; return 1;
}
static int allowed(void *ctx) { (void)ctx; return 1; }
static int authorize(void *ctx, uint64_t pc, uint32_t len, const uint8_t *bytes,
                     uint64_t want0, uint64_t want1, uint64_t *p0, uint64_t *p1) {
    (void)ctx; (void)pc;
    ++auth_calls;
    if (!allow_auth || len != sizeof(guest) || !bytes ||
        memcmp(bytes, guest, sizeof(guest)) != 0 ||
        (want0 && want0 != 0x123u) ||
        (want1 && want1 != UINT64_MAX)) return 0;
    *p0 = 0x123u; *p1 = UINT64_MAX;
    return 1;
}
static void publish(uint64_t pc) {
    uint8_t cir[40] = {'C','I','R','3',40u};
    for (unsigned i = 0u; i < 8u; ++i) cir[8u + i] = (uint8_t)(pc >> (8u * i));
    cir[34] = 1u;
    assert(WafexCirSidecarRegisterRecordEx(
        &sc, pc, guest, sizeof(guest), cir, sizeof(cir), WAFEX_CIR_SRC_REAL_FEX_IR));
}
static uint32_t probe(uint64_t pc, const uint8_t *bytes) {
    return wafex_cir_try_cross_asid_pfn_rebind(&sc, pc, asid, 7u, 8u, bytes, sizeof(guest));
}
static uint64_t find_pc(uint64_t pc, int same_bucket) {
    for (uint64_t q = pc + 4u; q < pc + 0x100000u; q += 4u) {
        if ((wafex_cir_absent_pc_bucket(q) == wafex_cir_absent_pc_bucket(pc)) == same_bucket)
            return q;
    }
    assert(0);
    return 0u;
}
static void check_index(void) {
    uint32_t expected[WAFEX_CIR_ABSENT_PC_CAP] = {0};
    assert(sc.absent_pc_ready);
    for (uint32_t i = 0u; i < WAFEX_CIR_SIDECAR_CAP; ++i) {
        if (sc.records[i].valid) ++expected[wafex_cir_absent_pc_bucket(sc.records[i].pc)];
    }
    assert(memcmp(expected, sc.absent_pc_refs, sizeof(expected)) == 0);
}

int main(void) {
    struct WafexCirPageAuthOps auth = {0};
    auth.sync_and_get_epoch = sync_epoch;
    auth.authorize_exec_block = authorize;
    auth.get_coarse_code_gen = coarse;
    auth.strict_rebind_allowed = allowed;
    const uint64_t pc = 0x400100u;
    const uint64_t collision = find_pc(pc, 1);
    const uint64_t absent = find_pc(pc, 0);
    const uint8_t wrong[2] = {0xccu, 0x90u};
    WafexCirSidecarInit(&sc, &auth, 1u, 64u);
    assert(WafexCirSidecarSetStrictRebindEnabled(&sc, 1u));
    unsigned calls = auth_calls;
    assert(probe(absent, guest) == WAFEX_CIR_SIDECAR_SLOT_NONE);
    assert(auth_calls == calls + 1u); /* Default off uses the original path. */
    publish(pc);
    assert(WafexCirSidecarSetAbsentPcEnabled(&sc, 1u)); /* Rebuild live entries. */
    check_index();
    asid = 2u;
    calls = auth_calls;
    assert(probe(absent, guest) == WAFEX_CIR_SIDECAR_SLOT_NONE);
    assert(auth_calls == calls && sc.absent_pc_skips == 1u);
    assert(probe(pc, guest) != WAFEX_CIR_SIDECAR_SLOT_NONE);
    assert(auth_calls == calls + 1u && sc.absent_pc_possible == 1u);
    assert(sc.absent_pc_rebind_hits == 1u);
    check_index();

    /* A collision never authorizes or changes the exact PC/byte checks. */
    calls = auth_calls;
    assert(probe(collision, guest) == WAFEX_CIR_SIDECAR_SLOT_NONE);
    assert(auth_calls == calls + 1u);
    assert(probe(pc, wrong) == WAFEX_CIR_SIDECAR_SLOT_NONE);
    allow_auth = 0;
    assert(probe(pc, guest) == WAFEX_CIR_SIDECAR_SLOT_NONE);
    allow_auth = 1;

    publish(collision);
    publish(pc); /* Replacement keeps exactly one reference. */
    check_index();
    assert(WafexCirSidecarInvalidatePc(&sc, asid, pc) == 1u);
    check_index(); /* The colliding entry remains visible. */
    asid = 3u;
    assert(probe(collision, guest) != WAFEX_CIR_SIDECAR_SLOT_NONE);
    check_index();
    assert(WafexCirSidecarInvalidatePfn(&sc, 0x123u) == 1u);
    check_index();

    /* Fill and evict; deletion must not hide any surviving record. */
    for (uint32_t i = 0u; i <= WAFEX_CIR_SIDECAR_CAP; ++i) {
        publish(pc + (uint64_t)i * 8u);
        check_index();
    }
    assert(sc.stats.evictions != 0u);
    const uint64_t skips = sc.absent_pc_skips;
    WafexCirSidecarFlush(&sc);
    check_index();
    assert(probe(absent, guest) == WAFEX_CIR_SIDECAR_SLOT_NONE);
    assert(sc.absent_pc_skips == skips + 1u);

    /* Overflow or uncertain accounting fails open to the original probe. */
    publish(pc);
    sc.absent_pc_refs[wafex_cir_absent_pc_bucket(pc)] = UINT32_MAX;
    asid = 4u;
    publish(pc);
    assert(!sc.absent_pc_ready);
    asid = 5u;
    assert(probe(pc, guest) != WAFEX_CIR_SIDECAR_SLOT_NONE);
    assert(sc.absent_pc_unavailable != 0u);
    assert(WafexCirSidecarSetAbsentPcEnabled(&sc, 1u));
    check_index();
    sc.jit_busy = 1u;
    assert(!WafexCirSidecarSetAbsentPcEnabled(&sc, 0u));
    sc.jit_busy = 0u;
    assert(WafexCirSidecarSetAbsentPcEnabled(&sc, 0u));
    publish(absent);
    assert(WafexCirSidecarSetAbsentPcEnabled(&sc, 1u));
    check_index();
    puts("PASS CIR_ABSENT_PC_NATIVE");
    return 0;
}
