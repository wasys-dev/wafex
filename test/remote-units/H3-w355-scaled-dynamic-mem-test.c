// SPDX-License-Identifier: MIT
// H3 W355 ASan+UBSan -Werror Unit Test for CIR3 Scaled/Dynamic Memory Addressing
// (WAFEX_CIR3_OP_LOAD_SCALED=59u, WAFEX_CIR3_OP_STORE_SCALED=60u).
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ColdIR2BExecute.h"
#include "SnapshotFrame.h"

static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void wr64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; ++i) p[i] = (uint8_t)(v >> (8 * i));
}
static uint64_t rd64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= ((uint64_t)p[i]) << (8 * i);
    return v;
}

struct MemCtx {
    uint64_t base_va;
    uint8_t mem[4096];
    int ro_hi_half;         /* probe_write fails for ea >= base_va + 2048 */
    int fail_write_call;    /* write fails on nth call (1-based) to trigger rollback */
    int write_calls;
    int probe_calls;
};

static int m_read(void *ctx, uint64_t addr, uint8_t w, uint64_t *out) {
    struct MemCtx *m = (struct MemCtx *)ctx;
    if (addr < m->base_va || addr - m->base_va + w > sizeof(m->mem)) return -1;
    uint64_t v = 0;
    for (uint8_t i = 0; i < w; ++i) v |= ((uint64_t)m->mem[addr - m->base_va + i]) << (8 * i);
    *out = v;
    return 0;
}
static int m_probe_write(void *ctx, uint64_t addr, uint8_t w) {
    struct MemCtx *m = (struct MemCtx *)ctx;
    ++m->probe_calls;
    if (addr < m->base_va || addr - m->base_va + w > sizeof(m->mem)) return -1;
    if (m->ro_hi_half && addr >= m->base_va + 2048u) return -1;
    return 0;
}
static int m_write(void *ctx, uint64_t addr, uint8_t w, uint64_t val) {
    struct MemCtx *m = (struct MemCtx *)ctx;
    ++m->write_calls;
    if (m->fail_write_call > 0 && m->write_calls == m->fail_write_call) return -1;
    if (addr < m->base_va || addr - m->base_va + w > sizeof(m->mem)) return -1;
    for (uint8_t i = 0; i < w; ++i) m->mem[addr - m->base_va + i] = (uint8_t)(val >> (8 * i));
    return 0;
}

static uint32_t build_blob(uint8_t *out, uint64_t entry, uint8_t nrec, const uint8_t (*recs)[16]) {
    const uint32_t total = 40u + (uint32_t)nrec * 16u;
    memset(out, 0, total);
    out[0] = 'C'; out[1] = 'I'; out[2] = 'R'; out[3] = '3';
    wr32(out + 4, total);
    wr64(out + 8, entry);
    wr64(out + 16, entry + 4u);
    out[32] = 0u; /* StraightLine */
    wr16(out + 34, 1u);
    wr32(out + 36, nrec);
    for (uint8_t i = 0; i < nrec; ++i) memcpy(out + 40u + i * 16u, recs[i], 16u);
    return total;
}

static void mk_rec(uint8_t *r, uint8_t op, uint8_t w, uint8_t dst, uint8_t src, uint8_t src2,
                   uint8_t fm, uint16_t rsv, uint64_t imm) {
    r[0] = op; r[1] = w; r[2] = dst; r[3] = src; r[4] = src2; r[5] = fm;
    wr16(r + 6, rsv); wr64(r + 8, imm);
}

static void reset_frame(uint8_t *frame, uint64_t rip, uint64_t base_va) {
    memset(frame, 0, SnapshotFrameSize);
    wr64(frame + SnapshotRip, rip);
    wr64(frame + SnapshotGpr + 0 * 8, base_va); /* rax = base */
}

int main(void) {
    const uint64_t BASE = 0x20000000ULL;
    const uint64_t RIP = 0x400000ULL;
    _Alignas(16) uint8_t frame[SnapshotFrameSize];
    uint8_t blob[128], recs[4][16];
    struct MemCtx mem;
    WafexColdIRMemOps mops = { &mem, m_read, m_probe_write, m_write };
    WafexColdIR2BResult res;
    int pos = 0, neg = 0;

    /* 1. Positive: all 16 (scale in {1,2,4,8} x width in {1,2,4,8}) LOAD_SCALED + STORE_SCALED */
    for (uint16_t sl = 0; sl < 4u; ++sl) {
        const uint8_t widths[4] = {1u, 2u, 4u, 8u};
        for (int wi = 0; wi < 4; ++wi) {
            const uint8_t w = widths[wi];
            const uint64_t idx = 3ULL;
            const uint64_t off = (idx << sl);
            const uint64_t pat = 0x8123456789abcdefULL & (w == 8u ? ~0ULL : ((1ULL << (w * 8u)) - 1ULL));
            memset(&mem, 0, sizeof(mem)); mem.base_va = BASE;
            for (uint8_t k = 0; k < w; ++k) mem.mem[off + k] = (uint8_t)(pat >> (8u * k));
            reset_frame(frame, RIP, BASE);
            wr64(frame + SnapshotGpr + 1 * 8, idx); /* rcx = idx */
            mk_rec(recs[0], WAFEX_CIR3_OP_LOAD_SCALED, w, 2u /*rdx*/, 0u /*rax*/, 1u /*rcx*/, 0u, sl, 0u);
            uint32_t bl = build_blob(blob, RIP, 1u, recs);
            assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, bl, 4u, &mops, &res) == 1);
            assert(res.status == WAFEX_CIR3_OK && res.completed_insns == 1u && res.next_rip == RIP + 4u);
            assert(rd64(frame + SnapshotGpr + 2 * 8) == pat);
            ++pos;

            /* Store scaled at same EA + disp=64 */
            memset(&mem, 0, sizeof(mem)); mem.base_va = BASE;
            reset_frame(frame, RIP, BASE);
            wr64(frame + SnapshotGpr + 1 * 8, idx);
            wr64(frame + SnapshotGpr + 2 * 8, pat);
            mk_rec(recs[0], WAFEX_CIR3_OP_STORE_SCALED, w, 2u /*val=rdx*/, 0u, 1u, WAFEX_CIR3_FM_IMM_MODE, sl, 64ULL);
            bl = build_blob(blob, RIP, 1u, recs);
            assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, bl, 4u, &mops, &res) == 1);
            uint64_t got = 0;
            assert(m_read(&mem, BASE + off + 64ULL, w, &got) == 0 && got == pat);
            ++pos;
        }
    }

    /* 2. Negative disp + 64-bit wrap + 32-bit zero-extend + sign-extend + store->load forwarding */
    memset(&mem, 0, sizeof(mem)); mem.base_va = BASE;
    wr64(mem.mem + 0x100 - 16, 0x1122334455667788ULL);
    reset_frame(frame, RIP, BASE + 0x100);
    wr64(frame + SnapshotGpr + 1 * 8, 0xdeadbeef00000002ULL); /* upper 32b garbage! */
    /* rsv = 0x4 (w32) | 0x3 (scale=8) -> idx=2*8=16, disp=-32 -> net -16 */
    mk_rec(recs[0], WAFEX_CIR3_OP_LOAD_SCALED, 8u, 2u, 0u, 1u, WAFEX_CIR3_FM_IMM_MODE, 0x4u | 0x3u, (uint64_t)(int64_t)-32);
    uint32_t bl = build_blob(blob, RIP, 1u, recs);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, bl, 4u, &mops, &res) == 1);
    assert(rd64(frame + SnapshotGpr + 2 * 8) == 0x1122334455667788ULL);
    ++pos;

    /* 64-bit wrap: base+0x100 + ((-1ULL)<<3) + 8 == base+0x100 */
    reset_frame(frame, RIP, BASE + 0x100);
    wr64(mem.mem + 0x100, 0xfeedfacecafebeefULL);
    wr64(frame + SnapshotGpr + 1 * 8, UINT64_MAX);
    mk_rec(recs[0], WAFEX_CIR3_OP_LOAD_SCALED, 8u, 2u, 0u, 1u, WAFEX_CIR3_FM_IMM_MODE, 0x3u, 8ULL);
    bl = build_blob(blob, RIP, 1u, recs);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, bl, 4u, &mops, &res) == 1);
    assert(rd64(frame + SnapshotGpr + 2 * 8) == 0xfeedfacecafebeefULL);
    ++pos;

    /* Sign-extend byte 0x80 -> 0xffffffffffffff80 */
    mem.mem[12] = 0x80u;
    reset_frame(frame, RIP, BASE);
    wr64(frame + SnapshotGpr + 1 * 8, 3ULL);
    mk_rec(recs[0], WAFEX_CIR3_OP_LOAD_SCALED, 1u, 2u, 0u, 1u, WAFEX_CIR3_FM_SIGN_EXTEND, 0x2u, 0u);
    bl = build_blob(blob, RIP, 1u, recs);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, bl, 4u, &mops, &res) == 1);
    assert(rd64(frame + SnapshotGpr + 2 * 8) == 0xffffffffffffff80ULL);
    ++pos;

    /* Shadow forwarding: STORE_SCALED then LOAD_SCALED at same EA */
    memset(&mem, 0, sizeof(mem)); mem.base_va = BASE;
    reset_frame(frame, RIP, BASE);
    wr64(frame + SnapshotGpr + 1 * 8, 5ULL);
    wr64(frame + SnapshotGpr + 2 * 8, 0xaabbccddeeff0011ULL);
    mk_rec(recs[0], WAFEX_CIR3_OP_STORE_SCALED, 8u, 2u, 0u, 1u, 0u, 0x3u, 0u);
    mk_rec(recs[1], WAFEX_CIR3_OP_LOAD_SCALED, 8u, 3u, 0u, 1u, 0u, 0x3u, 0u);
    bl = build_blob(blob, RIP, 2u, recs);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, bl, 4u, &mops, &res) == 1);
    assert(rd64(frame + SnapshotGpr + 3 * 8) == 0xaabbccddeeff0011ULL);
    ++pos;

    /* 3. Negatives: invalid reserved bits, invalid width, sign_ext on w=8, imm w/o IMM_MODE */
    reset_frame(frame, RIP, BASE);
    mk_rec(recs[0], WAFEX_CIR3_OP_LOAD_SCALED, 4u, 2u, 0u, 1u, 0u, 0x0008u, 0u);
    bl = build_blob(blob, RIP, 1u, recs);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, bl, 4u, &mops, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_BAD_RESERVED && res.committed_store == 0u); ++neg;

    mk_rec(recs[0], WAFEX_CIR3_OP_LOAD_SCALED, 3u, 2u, 0u, 1u, 0u, 0u, 0u);
    bl = build_blob(blob, RIP, 1u, recs);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, bl, 4u, &mops, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_BAD_WIDTH); ++neg;

    mk_rec(recs[0], WAFEX_CIR3_OP_LOAD_SCALED, 8u, 2u, 0u, 1u, WAFEX_CIR3_FM_SIGN_EXTEND, 0u, 0u);
    bl = build_blob(blob, RIP, 1u, recs);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, bl, 4u, &mops, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_BAD_FLAGS_MODE); ++neg;

    mk_rec(recs[0], WAFEX_CIR3_OP_LOAD_SCALED, 4u, 2u, 0u, 1u, 0u, 0u, 4ULL);
    bl = build_blob(blob, RIP, 1u, recs);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, bl, 4u, &mops, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_BAD_OPERAND); ++neg;

    /* Cross-page LOAD_SCALED and STORE_SCALED rejected with 0 writes */
    memset(&mem, 0, sizeof(mem)); mem.base_va = BASE;
    reset_frame(frame, RIP, BASE + 0xfffULL);
    wr64(frame + SnapshotGpr + 1 * 8, 0ULL);
    mk_rec(recs[0], WAFEX_CIR3_OP_STORE_SCALED, 2u, 2u, 0u, 1u, 0u, 0u, 0u);
    bl = build_blob(blob, RIP, 1u, recs);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, bl, 4u, &mops, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_BAD_EA && mem.write_calls == 0); ++neg;

    /* RO second store after valid first store -> Phase-2 rejects with 0 writes! */
    memset(&mem, 0, sizeof(mem)); mem.base_va = BASE; mem.ro_hi_half = 1;
    wr64(mem.mem + 0, 0x5555555555555555ULL);
    reset_frame(frame, RIP, BASE);
    wr64(frame + SnapshotGpr + 1 * 8, 0ULL);
    wr64(frame + SnapshotGpr + 2 * 8, 0xaaaaaaaaaaaaaaaaULL);
    mk_rec(recs[0], WAFEX_CIR3_OP_STORE_SCALED, 8u, 2u, 0u, 1u, 0u, 0u, 0u);
    mk_rec(recs[1], WAFEX_CIR3_OP_STORE_SCALED, 8u, 2u, 0u, 1u, WAFEX_CIR3_FM_IMM_MODE, 0u, 2048ULL);
    bl = build_blob(blob, RIP, 2u, recs);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, bl, 4u, &mops, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_MEM_PROBE_FAULT && mem.write_calls == 0);
    assert(rd64(mem.mem + 0) == 0x5555555555555555ULL); ++neg;

    /* Phase-3 rollback: store #2 write fails -> store #1 rolled back byte-for-byte! */
    memset(&mem, 0, sizeof(mem)); mem.base_va = BASE; mem.fail_write_call = 2;
    wr64(mem.mem + 0, 0x123456789abcdef0ULL);
    wr64(mem.mem + 16, 0x0fedcba987654321ULL);
    reset_frame(frame, RIP, BASE);
    wr64(frame + SnapshotGpr + 1 * 8, 2ULL);
    wr64(frame + SnapshotGpr + 2 * 8, 0xdeadbeefdeadbeefULL);
    mk_rec(recs[0], WAFEX_CIR3_OP_STORE_SCALED, 8u, 2u, 0u, 1u, WAFEX_CIR3_FM_IMM_MODE, 0x3u, (uint64_t)(int64_t)-16);
    mk_rec(recs[1], WAFEX_CIR3_OP_STORE_SCALED, 8u, 2u, 0u, 1u, 0u, 0x3u, 0u);
    bl = build_blob(blob, RIP, 2u, recs);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, bl, 4u, &mops, &res) == 0);
    assert(res.committed_store == 0u);
    assert(rd64(mem.mem + 0) == 0x123456789abcdef0ULL);
    assert(rd64(mem.mem + 16) == 0x0fedcba987654321ULL);
    assert(rd64(frame + SnapshotRip) == RIP); ++neg;

    printf("H3_W355_SCALED_DYNAMIC_MEM_PASS pos=%d neg=%d rollback_exact=1\n", pos, neg);
    return 0;
}
