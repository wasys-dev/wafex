// SPDX-License-Identifier: MIT
// H3 W395 unit test:
//   1. WAFEX_CIR3_OP_COND_SUB_NZCV (65u) exact ConditionalFlagOps.cpp semantics
//      (true/false cond, 32/64-bit, imm-mode, FalseNZCV !C polarity, negative rejects).
//   2. CIR4 !FromNZCV reg-reg OP_SUB temp_pred (0x04) diamond (taken + not-taken)
//      preserving outer guest NZCV/PF/AF bit-for-bit.
#include <assert.h>
#include <stddef.h>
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
static void wr64(uint8_t *p, uint64_t v) { wr32(p, (uint32_t)v); wr32(p + 4u, (uint32_t)(v >> 32)); }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4u) << 32); }

static void emit_rec_at(uint8_t *r, uint8_t op, uint8_t w, uint8_t dst, uint8_t src,
                        uint8_t src2, uint8_t fm, uint16_t rsv, uint64_t imm) {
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

static void emit_blk(uint8_t *blk, uint16_t rstart, uint16_t rcnt, uint8_t term,
                     uint8_t cond, uint8_t eflags, uint8_t ginsns, uint64_t ft, uint64_t tk) {
    wr16(blk + 0u, rstart); wr16(blk + 2u, rcnt);
    blk[4] = term; blk[5] = cond; blk[6] = eflags; blk[7] = ginsns;
    wr64(blk + 8u, ft); wr64(blk + 16u, tk);
}

static uint32_t get_sf(const uint8_t *f) { return (f[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] >> 7) & 1u; }
static uint32_t get_zf(const uint8_t *f) { return (f[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] >> 6) & 1u; }
static uint32_t get_cf(const uint8_t *f) { return ((f[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] >> 5) & 1u) ^ 1u; }
static uint32_t get_of(const uint8_t *f) { return (f[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] >> 4) & 1u; }

int main(void) {
    const uint64_t kEntry = 0x404000ULL;
    const uint64_t kExit = 0x404020ULL;
    uint8_t frame[SnapshotFrameSize];
    uint8_t blob[WAFEX_CIR3_HEADER_BYTES + 16u * WAFEX_CIR3_RECORD_BYTES];
    WafexColdIR2BResult res;

    // 1. OP_COND_SUB_NZCV (65u) TRUE cond (EQ=4): 64-bit 5 - 10 -> SF=1, ZF=0, CF=1 (borrow), OF=0.
    size_t len = init_cir3(blob, kEntry, kEntry + 4u, 1u);
    emit_rec_at(blob + WAFEX_CIR3_HEADER_BYTES, (uint8_t)WAFEX_CIR3_OP_COND_SUB_NZCV,
                8u, 0u, 0u, 1u, 0x40u, 0x0002u, 0u);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 0u, 5ULL);
    wr64(frame + SnapshotGpr + 8u, 10ULL);
    frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = 0x40u; // ZF=1 -> EQ true
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 1);
    assert(get_sf(frame) == 1u && get_zf(frame) == 0u && get_cf(frame) == 1u && get_of(frame) == 0u);

    // 2. OP_COND_SUB_NZCV TRUE cond (EQ=4): 32-bit INT32_MIN - 1 -> SF=0, ZF=0, CF=0, OF=1.
    emit_rec_at(blob + WAFEX_CIR3_HEADER_BYTES, (uint8_t)WAFEX_CIR3_OP_COND_SUB_NZCV,
                4u, 0u, 0u, 1u, 0x40u, 0x0002u, 0u);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 0u, 0x80000000ULL);
    wr64(frame + SnapshotGpr + 8u, 1ULL);
    frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = 0x40u;
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 1);
    assert(get_sf(frame) == 0u && get_zf(frame) == 0u && get_cf(frame) == 0u && get_of(frame) == 1u);

    // 3. OP_COND_SUB_NZCV FALSE cond (EQ=4, ZF=0): writes FalseNZCV (0x0d = N=1, Z=1, !C=0 -> CF=1, V=1).
    emit_rec_at(blob + WAFEX_CIR3_HEADER_BYTES, (uint8_t)WAFEX_CIR3_OP_COND_SUB_NZCV,
                8u, 0u, 0u, 1u, 0x40u, 0x000du, 0u);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = 0x00u; // ZF=0 -> EQ false
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 1);
    assert(get_sf(frame) == 1u && get_zf(frame) == 1u && get_cf(frame) == 1u && get_of(frame) == 1u);

    // 4. FalseNZCV=0x02 (!C=1 -> architectural CF=0) + imm-mode TRUE (EQ=4, 10-10=0 -> ZF=1, CF=0).
    emit_rec_at(blob + WAFEX_CIR3_HEADER_BYTES, (uint8_t)WAFEX_CIR3_OP_COND_SUB_NZCV,
                8u, 0u, 0u, 0u, 0x41u, 0x0002u, 10ULL);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 0u, 10ULL);
    frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = 0x00u; // EQ false -> FalseNZCV=0x02
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 1);
    assert(get_sf(frame) == 0u && get_zf(frame) == 0u && get_cf(frame) == 0u && get_of(frame) == 0u);

    wr64(frame + SnapshotRip, kEntry);
    frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = 0x40u; // EQ true -> 10-10=0
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 1);
    assert(get_sf(frame) == 0u && get_zf(frame) == 1u && get_cf(frame) == 0u && get_of(frame) == 0u);

    // 5. Negative validation checks (reset SnapshotRip before every call).
    wr64(frame + SnapshotRip, kEntry);
    emit_rec_at(blob + WAFEX_CIR3_HEADER_BYTES, (uint8_t)WAFEX_CIR3_OP_COND_SUB_NZCV,
                3u, 0u, 0u, 1u, 0x40u, 0x0002u, 0u);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_BAD_WIDTH);

    wr64(frame + SnapshotRip, kEntry);
    emit_rec_at(blob + WAFEX_CIR3_HEADER_BYTES, (uint8_t)WAFEX_CIR3_OP_COND_SUB_NZCV,
                8u, 0u, 0u, 1u, 0x42u, 0x0002u, 0u);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_BAD_FLAGS_MODE);

    wr64(frame + SnapshotRip, kEntry);
    emit_rec_at(blob + WAFEX_CIR3_HEADER_BYTES, (uint8_t)WAFEX_CIR3_OP_COND_SUB_NZCV,
                8u, 0u, 0u, 1u, 0xa0u, 0x0002u, 0u); // PF cond 10 rejected
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_BAD_COND);

    wr64(frame + SnapshotRip, kEntry);
    emit_rec_at(blob + WAFEX_CIR3_HEADER_BYTES, (uint8_t)WAFEX_CIR3_OP_COND_SUB_NZCV,
                8u, 0u, 0u, 1u, 0x40u, 0x0010u, 0u);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_BAD_RESERVED);

    wr64(frame + SnapshotRip, kEntry);
    emit_rec_at(blob + WAFEX_CIR3_HEADER_BYTES, (uint8_t)WAFEX_CIR3_OP_COND_SUB_NZCV,
                8u, 2u, 0u, 1u, 0x40u, 0x0002u, 0u);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_BAD_OPERAND);

    // 6. CIR4 !FromNZCV reg-reg OP_SUB temp_pred (0x04) diamond:
    //    B0: temp_pred sub(rdi=7, rsi=6), jge(13) -> tk=B2, ft=B1
    //    B1: rax += 10 -> kExit
    //    B2: rax -= 5  -> kExit
    //    Outer NZCV/PF/AF MUST stay preserved bit-for-bit on both edges!
    const uint32_t kTotal4 = 24u + 3u * 24u + 3u * 16u;
    memset(blob, 0, kTotal4);
    blob[0] = 'C'; blob[1] = 'I'; blob[2] = 'R'; blob[3] = '4';
    wr32(blob + 4u, kTotal4);
    wr64(blob + 8u, kEntry);
    blob[16] = 3u; blob[17] = 3u; blob[18] = (uint8_t)WAFEX_CIR4_HDR_FLAG_SAFE_PRED; blob[19] = 0u;
    wr32(blob + 20u, 3u);
    emit_blk(blob + 24u, 0u, 1u, (uint8_t)WAFEX_CIR3_TERM_DIRECT_JCC, 13u /* SGE */,
             (uint8_t)(WAFEX_CIR4_EDGE_FT_INTERNAL | WAFEX_CIR4_EDGE_TK_INTERNAL | WAFEX_CIR4_EDGE_TEMP_PRED),
             2u, 1u, 2u);
    emit_blk(blob + 48u, 1u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 0u, 1u, kExit, 0u);
    emit_blk(blob + 72u, 2u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 0u, 1u, kExit, 0u);
    uint8_t *recs = blob + 24u + 3u * 24u;
    // B0 trailing temp_pred: OP_SUB w=8 dst=0 src=7(rdi) src2=6(rsi) fm=DISCARD_DST|WRITE_NZCV
    emit_rec_at(recs + 0u * 16u, (uint8_t)WAFEX_CIR3_OP_SUB, 8u, 0u, 7u, 6u,
                (uint8_t)(WAFEX_CIR3_FM_DISCARD_DST | WAFEX_CIR3_FM_WRITE_NZCV), 0u, 0u);
    // B1: rax += 10 (no flag writes)
    emit_rec_at(recs + 1u * 16u, (uint8_t)WAFEX_CIR3_OP_ADD, 8u, 0u, 0u, 0u,
                (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 10ULL);
    // B2: rax -= 5 (no flag writes)
    emit_rec_at(recs + 2u * 16u, (uint8_t)WAFEX_CIR3_OP_SUB, 8u, 0u, 0u, 0u,
                (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 5ULL);

    // 6a. Not-taken (3 < 5 -> +10 -> 110), outer NZCV=0xd0, PF=0x5a, AF=0x10 preserved!
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 0u * 8u, 100ULL);
    wr64(frame + SnapshotGpr + 7u * 8u, 3ULL);
    wr64(frame + SnapshotGpr + 6u * 8u, 5ULL);
    frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = 0xd0u;
    wr32(frame + SnapshotParity, 0x5au);
    wr32(frame + SnapshotAux, 0x10u);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, kTotal4, 8u, NULL, &res) == 1);
    assert(rd64(frame + SnapshotGpr + 0u * 8u) == 110ULL && rd64(frame + SnapshotRip) == kExit);
    assert(frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] == 0xd0u);
    assert(rd32(frame + SnapshotParity) == 0x5au && rd32(frame + SnapshotAux) == 0x10u);

    // 6b. Taken (5 >= 5 -> -5 -> 95), outer NZCV=0x90, PF=0x33, AF=0x00 preserved!
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 0u * 8u, 100ULL);
    wr64(frame + SnapshotGpr + 7u * 8u, 5ULL);
    wr64(frame + SnapshotGpr + 6u * 8u, 5ULL);
    frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = 0x90u;
    wr32(frame + SnapshotParity, 0x33u);
    wr32(frame + SnapshotAux, 0x00u);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, kTotal4, 8u, NULL, &res) == 1);
    assert(rd64(frame + SnapshotGpr + 0u * 8u) == 95ULL && rd64(frame + SnapshotRip) == kExit);
    assert(frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] == 0x90u);
    assert(rd32(frame + SnapshotParity) == 0x33u && rd32(frame + SnapshotAux) == 0x00u);

    puts("PASS [H3_W395_CONDSUB_DIAMOND] op65=ok true_false_nzcv=ok cir4_regreg_temp_pred=ok flags_preserved=1");
    return 0;
}
