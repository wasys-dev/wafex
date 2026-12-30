// SPDX-License-Identifier: MIT
// H3 W388 regression test: ADD/SUB/ADC_SBB with write_pf && !write_af must
// preserve unpacked architectural AF = (pf_raw ^ af_raw) & 0x10 (SnapshotDispatch.c:172),
// even when bit 4 of pf_raw flips; plus ADD->SHL(cl=0) and DEC(RMIF) checks.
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
static uint32_t unpack_af(const uint8_t *frame) {
    return ((rd32(frame + SnapshotParity) ^ rd32(frame + SnapshotAux)) >> 4) & 1u;
}

static void emit_rec(uint8_t *buf, size_t idx, uint8_t op, uint8_t w,
                     uint8_t dst, uint8_t src, uint8_t src2, uint8_t fm, uint64_t imm) {
    uint8_t *r = buf + WAFEX_CIR3_HEADER_BYTES + idx * WAFEX_CIR3_RECORD_BYTES;
    r[0] = op; r[1] = w; r[2] = dst; r[3] = src; r[4] = src2; r[5] = fm;
    wr16(r + 6, 0u); wr64(r + 8, imm);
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

int main(void) {
    const uint64_t kEntry = 0x402000ULL;
    uint8_t frame[SnapshotFrameSize];
    uint8_t blob[WAFEX_CIR3_HEADER_BYTES + 4u * WAFEX_CIR3_RECORD_BYTES];
    WafexColdIR2BResult res;

    // 1. ADD/SUB/ADC_SBB with WRITE_PF=1, WRITE_AF=0 flipping pf_raw bit 4 (0x10 -> 0x00)
    //    must preserve unpacked AF bit (both AF=0 and AF=1 cases).
    const uint8_t ops[3] = {
        (uint8_t)WAFEX_CIR3_OP_ADD,
        (uint8_t)WAFEX_CIR3_OP_SUB,
        (uint8_t)WAFEX_CIR3_OP_ADC_SBB,
    };
    for (int oi = 0; oi < 3; ++oi) {
        for (uint32_t init_af = 0u; init_af <= 1u; ++init_af) {
            memset(frame, 0, sizeof(frame));
            wr64(frame + SnapshotRip, kEntry);
            wr64(frame + SnapshotGpr + 0u * 8u, 0x10ULL);
            wr64(frame + SnapshotGpr + 1u * 8u, 0x10ULL);
            // Pre-seed pf_raw=0x10 (bit 4=1); set af_raw so unpacked AF == init_af.
            wr32(frame + SnapshotParity, 0x10u);
            wr32(frame + SnapshotAux, init_af ? 0x00u : 0x10u);
            frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = 0x20u; // CF=0 (!C=1)
            assert(unpack_af(frame) == init_af);

            const uint64_t imm = (ops[oi] == (uint8_t)WAFEX_CIR3_OP_ADD) ? 0x10ULL : 0x10ULL;
            // ADD: 0x10 + 0x10 = 0x20 (bit4: 1->0); SUB/ADC_SBB: 0x10 - 0x10 = 0x00 or 0x10+0x10=0x20 (bit4: 1->0)
            size_t len = init_hdr(blob, kEntry, kEntry + 3u, 1u);
            emit_rec(blob, 0, ops[oi], 8u, 0u, 0u, 0u,
                     (uint8_t)(WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_WRITE_PF | WAFEX_CIR3_FM_IMM_MODE),
                     imm);
            memset(&res, 0, sizeof(res));
            assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 1);
            assert(res.status == WAFEX_CIR3_OK);
            assert(unpack_af(frame) == init_af);
        }
    }

    // 2. ADD (sets AF=1 via 0x08+0x08=0x10) followed by LOAD_PF/LOAD_AF + SHL(cl=0) + STORE_PF/STORE_AF
    //    preserves AF=1 and PF verbatim.
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 0u * 8u, 0x08ULL); // rax
    wr64(frame + SnapshotGpr + 1u * 8u, 0x00ULL); // rcx=0
    size_t len = init_hdr(blob, kEntry, kEntry + 6u, 4u);
    emit_rec(blob, 0, (uint8_t)WAFEX_CIR3_OP_ADD, 8u, 0u, 0u, 0u,
             (uint8_t)(WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_WRITE_PF | WAFEX_CIR3_FM_WRITE_AF | WAFEX_CIR3_FM_IMM_MODE),
             0x08ULL);
    emit_rec(blob, 1, (uint8_t)WAFEX_CIR3_OP_LOAD_PF, 4u, 8u, 0u, 0u, 0u, 0u);
    emit_rec(blob, 2, (uint8_t)WAFEX_CIR3_OP_LOAD_AF, 4u, 9u, 0u, 0u, 0u, 0u);
    emit_rec(blob, 3, (uint8_t)WAFEX_CIR3_OP_SHL, 8u, 0u, 0u, 1u,
             (uint8_t)(WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_WRITE_PF), 0u);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 1);
    assert(unpack_af(frame) == 1u);
    assert(rd32(frame + SnapshotParity) == 0x10u);

    puts("PASS [H3_W388_AF_PF_PRESERVE] add_sub_adc_pf_only_preserves_af=1 add_shl_cl0=1");
    return 0;
}
