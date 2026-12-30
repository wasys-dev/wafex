// SPDX-License-Identifier: MIT
// H3 W389 unit test: WAFEX_CIR3_OP_SHIFT_FLAGS (64u) matching ShiftFlagOps.cpp.
// Tests LSL/LSR/ASR at count=0, 32/64 (masked 0), 1 (CF+OF+SF+ZF+PF), >1,
// imm-mode, InvertCF=0 vs InvertCF=1, narrow 8-bit LSL & ASR count>width,
// and invalid record rejects with SnapshotRip reset before each call.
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
static void wr64(uint8_t *p, uint64_t v) { wr32(p, (uint32_t)v); wr32(p + 4, (uint32_t)(v >> 32)); }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }

static void emit_rec(uint8_t *buf, size_t idx, uint8_t op, uint8_t w,
                     uint8_t dst, uint8_t src, uint8_t src2, uint8_t fm,
                     uint16_t rsv, uint64_t imm) {
    uint8_t *r = buf + WAFEX_CIR3_HEADER_BYTES + idx * WAFEX_CIR3_RECORD_BYTES;
    r[0] = op; r[1] = w; r[2] = dst; r[3] = src; r[4] = src2; r[5] = fm;
    wr16(r + 6, rsv); wr64(r + 8, imm);
}

static size_t init_hdr(uint8_t *buf, uint64_t entry, uint64_t ft, uint32_t recs) {
    const size_t total = WAFEX_CIR3_HEADER_BYTES + recs * WAFEX_CIR3_RECORD_BYTES;
    memset(buf, 0, total);
    buf[0] = 'C'; buf[1] = 'I'; buf[2] = 'R'; buf[3] = '3';
    wr32(buf + 4, (uint32_t)total);
    wr64(buf + 8, entry);
    wr64(buf + 16, ft);
    buf[32] = (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE;
    wr16(buf + 34, 1u);
    wr32(buf + 36, recs);
    return total;
}

static uint32_t get_sf(const uint8_t *f) { return (f[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] >> 7) & 1u; }
static uint32_t get_zf(const uint8_t *f) { return (f[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] >> 6) & 1u; }
static uint32_t get_cf(const uint8_t *f) { return ((f[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] >> 5) & 1u) ^ 1u; }
static uint32_t get_of(const uint8_t *f) { return (f[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] >> 4) & 1u; }

int main(void) {
    const uint64_t kEntry = 0x403000ULL;
    uint8_t frame[SnapshotFrameSize];
    uint8_t blob[WAFEX_CIR3_HEADER_BYTES + 2u * WAFEX_CIR3_RECORD_BYTES];
    WafexColdIR2BResult res;
    // Slots: src1=r3, cnt=r1, pf_in=r8, res=r0, dst=r9; rsv=(res_slot<<8)|pf_slot
    const uint16_t kRsv = (uint16_t)((0u << 8) | 8u);

    // 1. 64-bit LSL masked zero (cnt=0 and cnt=64) preserves NZCV/PF/AF and returns pf_in.
    size_t len = init_hdr(blob, kEntry, kEntry + 3u, 1u);
    emit_rec(blob, 0, (uint8_t)WAFEX_CIR3_OP_SHIFT_FLAGS, 8u, 9u, 3u, 1u, 0x02u, kRsv, 0u);
    const uint64_t z64[2] = {0ULL, 64ULL};
    for (int i = 0; i < 2; ++i) {
        memset(frame, 0, sizeof(frame));
        wr64(frame + SnapshotRip, kEntry);
        wr64(frame + SnapshotGpr + 3u * 8u, 0x55ULL);
        wr64(frame + SnapshotGpr + 0u * 8u, 0xaaULL);
        wr64(frame + SnapshotGpr + 1u * 8u, z64[i]);
        wr64(frame + SnapshotGpr + 8u * 8u, 0x5aULL);
        frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = 0xd0u; // SF=1,ZF=1,CF=1,OF=1
        wr32(frame + SnapshotParity, 0x5aULL);
        wr32(frame + SnapshotAux, 0x10u);
        memset(&res, 0, sizeof(res));
        assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 1);
        assert(rd64(frame + SnapshotGpr + 9u * 8u) == 0x5aULL);
        assert(frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] == 0xd0u);
        assert(rd32(frame + SnapshotParity) == 0x5aULL && rd32(frame + SnapshotAux) == 0x10u);
    }

    // 2. 32-bit LSL masked zero (cnt=32) preserves flags.
    emit_rec(blob, 0, (uint8_t)WAFEX_CIR3_OP_SHIFT_FLAGS, 4u, 9u, 3u, 1u, 0x02u, kRsv, 0u);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 1u * 8u, 32ULL);
    wr64(frame + SnapshotGpr + 8u * 8u, 0x33ULL);
    frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = 0x90u; // SF=1,ZF=0,CF=1,OF=1
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 1);
    assert(rd64(frame + SnapshotGpr + 9u * 8u) == 0x33ULL);
    assert(frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] == 0x90u);

    // 3. 64-bit LSL cnt=1 (InvertCF=1): 0x8000... << 1 = 0 -> CF=1, OF=1, SF=0, ZF=1, dst=0.
    emit_rec(blob, 0, (uint8_t)WAFEX_CIR3_OP_SHIFT_FLAGS, 8u, 9u, 3u, 1u, 0x02u, kRsv, 0u);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 3u * 8u, 0x8000000000000000ULL);
    wr64(frame + SnapshotGpr + 0u * 8u, 0ULL);
    wr64(frame + SnapshotGpr + 1u * 8u, 1ULL);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 1);
    assert(rd64(frame + SnapshotGpr + 9u * 8u) == 0ULL);
    assert(get_sf(frame) == 0u && get_zf(frame) == 1u && get_cf(frame) == 1u && get_of(frame) == 1u);

    // 4. InvertCF=0 flips packed bit 29 (architectural CF = raw_cf ^ 1).
    emit_rec(blob, 0, (uint8_t)WAFEX_CIR3_OP_SHIFT_FLAGS, 8u, 9u, 3u, 1u, 0x00u, kRsv, 0u);
    wr64(frame + SnapshotRip, kEntry);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 1);
    assert(get_cf(frame) == 0u);

    // 5. 64-bit LSR cnt=4: 0x0f >> 4 = 0, raw_cf=bit3=1 -> CF=1, OF=0, ZF=1.
    emit_rec(blob, 0, (uint8_t)WAFEX_CIR3_OP_SHIFT_FLAGS, 8u, 9u, 3u, 1u, 0x22u, kRsv, 0u);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 3u * 8u, 0x0fULL);
    wr64(frame + SnapshotGpr + 0u * 8u, 0ULL);
    wr64(frame + SnapshotGpr + 1u * 8u, 4ULL);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 1);
    assert(get_zf(frame) == 1u && get_cf(frame) == 1u && get_of(frame) == 0u);

    // 6. 64-bit ASR cnt=1: 0x8000... >>s 1 = 0xc000..., raw_cf=0, SF=1, OF=0.
    emit_rec(blob, 0, (uint8_t)WAFEX_CIR3_OP_SHIFT_FLAGS, 8u, 9u, 3u, 1u, 0x42u, kRsv, 0u);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 3u * 8u, 0x8000000000000000ULL);
    wr64(frame + SnapshotGpr + 0u * 8u, 0xc000000000000000ULL);
    wr64(frame + SnapshotGpr + 1u * 8u, 1ULL);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 1);
    assert(get_sf(frame) == 1u && get_zf(frame) == 0u && get_cf(frame) == 0u && get_of(frame) == 0u);

    // 7. Narrow 8-bit LSL uses bit 8 of untruncated res_val for raw_cf.
    emit_rec(blob, 0, (uint8_t)WAFEX_CIR3_OP_SHIFT_FLAGS, 1u, 9u, 3u, 1u, 0x02u, kRsv, 0u);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 3u * 8u, 0x80ULL);
    wr64(frame + SnapshotGpr + 0u * 8u, 0x100ULL);
    wr64(frame + SnapshotGpr + 1u * 8u, 1ULL);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 1);
    assert(rd64(frame + SnapshotGpr + 9u * 8u) == 0ULL && get_cf(frame) == 1u && get_zf(frame) == 1u);

    // 8. Narrow 8-bit ASR with cnt=31 (sh=30 >= 8) keeps sign bit for CF without shift UB.
    emit_rec(blob, 0, (uint8_t)WAFEX_CIR3_OP_SHIFT_FLAGS, 1u, 9u, 3u, 1u, 0x42u, kRsv, 0u);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 3u * 8u, 0x80ULL);
    wr64(frame + SnapshotGpr + 0u * 8u, 0xffULL);
    wr64(frame + SnapshotGpr + 1u * 8u, 31ULL);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 1);
    assert(rd64(frame + SnapshotGpr + 9u * 8u) == 0xffULL && get_sf(frame) == 1u && get_cf(frame) == 1u);

    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 3u * 8u, 0x7fULL);
    wr64(frame + SnapshotGpr + 0u * 8u, 0x00ULL);
    wr64(frame + SnapshotGpr + 1u * 8u, 31ULL);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 1);
    assert(rd64(frame + SnapshotGpr + 9u * 8u) == 0x00ULL && get_sf(frame) == 0u && get_zf(frame) == 1u && get_cf(frame) == 0u);

    // 9. Immediate-mode cnt=1 LSL works with src2=0.
    emit_rec(blob, 0, (uint8_t)WAFEX_CIR3_OP_SHIFT_FLAGS, 8u, 9u, 3u, 0u, 0x03u, kRsv, 1ULL);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 3u * 8u, 0x8000000000000000ULL);
    wr64(frame + SnapshotGpr + 0u * 8u, 0ULL);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 1);
    assert(get_cf(frame) == 1u && get_of(frame) == 1u && get_zf(frame) == 1u);

    // 10. Negative validation checks (reset SnapshotRip before every call).
    wr64(frame + SnapshotRip, kEntry);
    emit_rec(blob, 0, (uint8_t)WAFEX_CIR3_OP_SHIFT_FLAGS, 3u, 9u, 3u, 1u, 0x02u, kRsv, 0u);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_BAD_WIDTH);

    wr64(frame + SnapshotRip, kEntry);
    emit_rec(blob, 0, (uint8_t)WAFEX_CIR3_OP_SHIFT_FLAGS, 8u, 9u, 3u, 1u, 0x62u, kRsv, 0u);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_BAD_FLAGS_MODE);

    wr64(frame + SnapshotRip, kEntry);
    emit_rec(blob, 0, (uint8_t)WAFEX_CIR3_OP_SHIFT_FLAGS, 8u, 9u, 3u, 1u, 0x02u, 0x0040u, 0u);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_BAD_RESERVED);

    wr64(frame + SnapshotRip, kEntry);
    emit_rec(blob, 0, (uint8_t)WAFEX_CIR3_OP_SHIFT_FLAGS, 8u, 9u, 3u, 1u, 0x03u, kRsv, 1ULL);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_BAD_OPERAND);

    puts("PASS [H3_W389_SHIFT_FLAGS] op64=ok lsl_lsr_asr=ok masked_0_32_64=1 invert_cf=1 narrow8_asr_ubfree=1 imm=1");
    return 0;
}
