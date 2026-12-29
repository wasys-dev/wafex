// SPDX-License-Identifier: MIT
// H3 W387 unit test: WAFEX_CIR3_OP_LOAD_PF (62u), WAFEX_CIR3_OP_LOAD_AF (63u),
// and masked CL==0 / CL==64 flag preservation (SF/ZF/AF/PF/CF) in ColdIR2BExecute.c.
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
    const uint64_t kEntry = 0x401000ULL;
    uint8_t frame[SnapshotFrameSize];
    uint8_t blob[WAFEX_CIR3_HEADER_BYTES + 6u * WAFEX_CIR3_RECORD_BYTES];
    WafexColdIR2BResult res;

    // 1. Verify LOAD_PF & LOAD_AF return exact masked pf_raw & 0xff and af_raw & 0x10.
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr32(frame + SnapshotParity, 0x1a5u); // masked to 0xa5
    wr32(frame + SnapshotAux, 0x1f0u);    // masked to 0x10
    size_t len = init_hdr(blob, kEntry, kEntry + 3u, 2u);
    emit_rec(blob, 0, (uint8_t)WAFEX_CIR3_OP_LOAD_PF, 4u, 8u, 0u, 0u, 0u, 0u);
    emit_rec(blob, 1, (uint8_t)WAFEX_CIR3_OP_LOAD_AF, 4u, 9u, 0u, 0u, 0u, 0u);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 1);
    assert(res.status == WAFEX_CIR3_OK);
    assert(rd64(frame + SnapshotGpr + 8u * 8u) == 0xa5ULL);
    assert(rd64(frame + SnapshotGpr + 9u * 8u) == 0x10ULL);

    // 2. Reject invalid width (2) & non-zero fm/src on LOAD_PF/LOAD_AF.
    wr64(frame + SnapshotRip, kEntry);
    len = init_hdr(blob, kEntry, kEntry + 3u, 1u);
    emit_rec(blob, 0, (uint8_t)WAFEX_CIR3_OP_LOAD_PF, 2u, 8u, 0u, 0u, 0u, 0u);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_BAD_WIDTH);

    emit_rec(blob, 0, (uint8_t)WAFEX_CIR3_OP_LOAD_AF, 4u, 8u, 0u, 0u, 1u, 0u);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_BAD_FLAGS_MODE);

    emit_rec(blob, 0, (uint8_t)WAFEX_CIR3_OP_LOAD_PF, 4u, 8u, 1u, 0u, 0u, 0u);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_BAD_OPERAND);

    // 3. SHL rax = rbx << rcx with cl==0 and cl==64 preserves SF/ZF/CF/OF/PF/AF; cl==1 updates.
    len = init_hdr(blob, kEntry, kEntry + 3u, 1u);
    emit_rec(blob, 0, (uint8_t)WAFEX_CIR3_OP_SHL, 8u, 0u, 3u, 1u,
             (uint8_t)(WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_WRITE_PF), 0u);
    const uint64_t counts[2] = {0ULL, 64ULL};
    for (int i = 0; i < 2; ++i) {
        memset(frame, 0, sizeof(frame));
        wr64(frame + SnapshotRip, kEntry);
        wr64(frame + SnapshotGpr + 3u * 8u, 0x55ULL);
        wr64(frame + SnapshotGpr + 1u * 8u, counts[i]);
        frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = 0xc0u; // SF=1,ZF=1,CF=1,OF=0
        wr32(frame + SnapshotParity, 0x00u); // PF=1
        wr32(frame + SnapshotAux, 0x10u);    // AF=1
        memset(&res, 0, sizeof(res));
        assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 1);
        assert(rd64(frame + SnapshotGpr) == 0x55ULL);
        assert(frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] == 0xc0u);
        assert(rd32(frame + SnapshotParity) == 0x00u);
        assert(rd32(frame + SnapshotAux) == 0x10u);
    }
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 1u * 8u, 1ULL);
    wr32(frame + SnapshotParity, 0x01u); // PF=0 before shift
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 1);
    assert(rd64(frame + SnapshotGpr) == 0xaaULL);
    assert(rd32(frame + SnapshotParity) == 0xaau);

    puts("PASS [H3_W387_LOAD_PF_AF] op62=ok op63=ok shl_cl_0_64_preserve=1 shl_cl_1_update=1");
    return 0;
}
