// SPDX-License-Identifier: MIT
// H3 W356 ASan+UBSan -Werror Unit Test for CIR3 Read-Only FS/GS TLS Load
// (WAFEX_CIR3_OP_LOAD_TLS = 61u, rsv=0(FS) | 1(GS), zero writes to FSBase/GSBase).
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

struct TlsMem {
    uint64_t fs_va;
    uint64_t gs_va;
    uint8_t fs_page[4096];
    uint8_t gs_page[4096];
    int unmap_fs;
    int writes;
};
static int t_read(void *ctx, uint64_t addr, uint8_t w, uint64_t *out) {
    struct TlsMem *m = (struct TlsMem *)ctx;
    const uint8_t *pg = NULL;
    uint64_t off = 0;
    if (!m->unmap_fs && addr >= m->fs_va && addr - m->fs_va + w <= 4096u) {
        pg = m->fs_page; off = addr - m->fs_va;
    } else if (addr >= m->gs_va && addr - m->gs_va + w <= 4096u) {
        pg = m->gs_page; off = addr - m->gs_va;
    } else {
        return -1;
    }
    uint64_t v = 0;
    for (uint8_t i = 0; i < w; ++i) v |= ((uint64_t)pg[off + i]) << (8 * i);
    *out = v;
    return 0;
}
static int t_probe(void *ctx, uint64_t a, uint8_t w) { (void)ctx; (void)a; (void)w; return -1; }
static int t_write(void *ctx, uint64_t a, uint8_t w, uint64_t v) {
    struct TlsMem *m = (struct TlsMem *)ctx;
    (void)a; (void)w; (void)v; ++m->writes; return -1;
}

static uint32_t build_blob(uint8_t *out, uint64_t entry, uint8_t nrec, const uint8_t (*recs)[16]) {
    const uint32_t total = 40u + (uint32_t)nrec * 16u;
    memset(out, 0, total);
    out[0] = 'C'; out[1] = 'I'; out[2] = 'R'; out[3] = '3';
    wr32(out + 4, total); wr64(out + 8, entry); wr64(out + 16, entry + 9u);
    out[32] = 0u; wr16(out + 34, 1u); wr32(out + 36, nrec);
    for (uint8_t i = 0; i < nrec; ++i) memcpy(out + 40u + i * 16u, recs[i], 16u);
    return total;
}
static void mk_rec(uint8_t *r, uint8_t op, uint8_t w, uint8_t dst, uint8_t src, uint8_t src2,
                   uint8_t fm, uint16_t rsv, uint64_t imm) {
    r[0] = op; r[1] = w; r[2] = dst; r[3] = src; r[4] = src2; r[5] = fm;
    wr16(r + 6, rsv); wr64(r + 8, imm);
}
static void reset_frame(uint8_t *frame, uint64_t rip, uint64_t fs_base, uint64_t gs_base) {
    memset(frame, 0, SnapshotFrameSize);
    wr64(frame + SnapshotRip, rip);
    wr64(frame + SnapshotFsBase, fs_base);
    wr64(frame + SnapshotGsBase, gs_base);
}

int main(void) {
    const uint64_t RIP = 0x401000ULL;
    const uint64_t FS_BASE = 0x70001000ULL;
    const uint64_t GS_BASE = 0x70002000ULL;
    const uint64_t CANARY = 0x9e3779b97f4a7c00ULL;
    _Alignas(16) uint8_t frame[SnapshotFrameSize];
    uint8_t blob[128], recs[2][16];
    struct TlsMem mem;
    memset(&mem, 0, sizeof(mem));
    mem.fs_va = FS_BASE; mem.gs_va = GS_BASE;
    wr64(mem.fs_page + 0x00, FS_BASE);          /* TCB self-pointer at fs:0x0 */
    wr64(mem.fs_page + 0x28, CANARY);           /* Stack canary at fs:0x28 */
    wr64(mem.gs_page + 0x10, 0xfeedface12345678ULL);
    wr64(mem.fs_page + 0x80 - 8, 0xcafebabe87654321ULL);
    WafexColdIRMemOps mops = { &mem, t_read, t_probe, t_write };
    WafexColdIR2BResult res;
    int pos = 0, neg = 0;

    /* 1. Positive: fs:0x0 TCB pointer load (read-only; FSBase/GSBase untouched!) */
    reset_frame(frame, RIP, FS_BASE, GS_BASE);
    mk_rec(recs[0], WAFEX_CIR3_OP_LOAD_TLS, 8u, 0u /*rax*/, 0u, 0u, 0u, 0u /*FS*/, 0u);
    uint32_t bl = build_blob(blob, RIP, 1u, recs);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, bl, 4u, &mops, &res) == 1);
    assert(rd64(frame + SnapshotGpr) == FS_BASE);
    assert(rd64(frame + SnapshotFsBase) == FS_BASE && rd64(frame + SnapshotGsBase) == GS_BASE);
    assert(mem.writes == 0); ++pos;

    /* 2. Positive: fs:0x28 stack canary load + xor canary check (0 == match!) */
    reset_frame(frame, RIP, FS_BASE, GS_BASE);
    wr64(frame + SnapshotGpr + 1 * 8, CANARY); /* rcx = saved canary */
    mk_rec(recs[0], WAFEX_CIR3_OP_LOAD_TLS, 8u, 0u /*rax*/, 0u, 0u, WAFEX_CIR3_FM_IMM_MODE, 0u /*FS*/, 0x28u);
    mk_rec(recs[1], WAFEX_CIR3_OP_XOR, 8u, 0u, 0u, 1u, WAFEX_CIR3_FM_WRITE_NZCV, 0u, 0u);
    bl = build_blob(blob, RIP, 2u, recs);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, bl, 4u, &mops, &res) == 1);
    assert(rd64(frame + SnapshotGpr) == 0ULL); /* canary matched! */
    assert(rd64(frame + SnapshotFsBase) == FS_BASE && mem.writes == 0); ++pos;

    /* 3. Positive: gs:0x10 load */
    reset_frame(frame, RIP, FS_BASE, GS_BASE);
    mk_rec(recs[0], WAFEX_CIR3_OP_LOAD_TLS, 8u, 2u /*rdx*/, 0u, 0u, WAFEX_CIR3_FM_IMM_MODE, 1u /*GS*/, 0x10u);
    bl = build_blob(blob, RIP, 1u, recs);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, bl, 4u, &mops, &res) == 1);
    assert(rd64(frame + SnapshotGpr + 2 * 8) == 0xfeedface12345678ULL);
    assert(rd64(frame + SnapshotGsBase) == GS_BASE && mem.writes == 0); ++pos;

    /* 4. Positive: negative displacement from FSBase (FSBase+0x80 + (-8)) */
    reset_frame(frame, RIP, FS_BASE + 0x80, GS_BASE);
    mk_rec(recs[0], WAFEX_CIR3_OP_LOAD_TLS, 8u, 3u /*rbx*/, 0u, 0u, WAFEX_CIR3_FM_IMM_MODE, 0u /*FS*/, (uint64_t)(int64_t)-8);
    bl = build_blob(blob, RIP, 1u, recs);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, bl, 4u, &mops, &res) == 1);
    assert(rd64(frame + SnapshotGpr + 3 * 8) == 0xcafebabe87654321ULL); ++pos;

    /* 5. Positive: sign-extended byte load from fs:0x29 */
    mem.fs_page[0x29] = 0xfe;
    reset_frame(frame, RIP, FS_BASE, GS_BASE);
    mk_rec(recs[0], WAFEX_CIR3_OP_LOAD_TLS, 1u, 0u, 0u, 0u, WAFEX_CIR3_FM_IMM_MODE | WAFEX_CIR3_FM_SIGN_EXTEND, 0u, 0x29u);
    bl = build_blob(blob, RIP, 1u, recs);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, bl, 4u, &mops, &res) == 1);
    assert(rd64(frame + SnapshotGpr) == 0xfffffffffffffffeULL); ++pos;

    /* 6. Negative: unmapped FSBase -> WAFEX_CIR3_ERR_MEM_READ_FAULT, 0 side effects */
    mem.unmap_fs = 1;
    reset_frame(frame, RIP, FS_BASE, GS_BASE);
    mk_rec(recs[0], WAFEX_CIR3_OP_LOAD_TLS, 8u, 0u, 0u, 0u, WAFEX_CIR3_FM_IMM_MODE, 0u, 0x28u);
    bl = build_blob(blob, RIP, 1u, recs);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, bl, 4u, &mops, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_MEM_READ_FAULT && rd64(frame + SnapshotRip) == RIP && mem.writes == 0);
    mem.unmap_fs = 0; ++neg;

    /* 7. Negative: cross-page FSBase+0xfff width=2 -> WAFEX_CIR3_ERR_BAD_EA */
    reset_frame(frame, RIP, FS_BASE + 0xfffULL, GS_BASE);
    mk_rec(recs[0], WAFEX_CIR3_OP_LOAD_TLS, 2u, 0u, 0u, 0u, 0u, 0u, 0u);
    bl = build_blob(blob, RIP, 1u, recs);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, bl, 4u, &mops, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_BAD_EA && mem.writes == 0); ++neg;

    /* 8. Negative: invalid segment selector (rsv=2, e.g., DS/ES) & reserved bit (rsv=0x10) */
    reset_frame(frame, RIP, FS_BASE, GS_BASE);
    mk_rec(recs[0], WAFEX_CIR3_OP_LOAD_TLS, 8u, 0u, 0u, 0u, 0u, 2u, 0u);
    bl = build_blob(blob, RIP, 1u, recs);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, bl, 4u, &mops, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_BAD_RESERVED); ++neg;

    mk_rec(recs[0], WAFEX_CIR3_OP_LOAD_TLS, 8u, 0u, 0u, 0u, 0u, 0x10u, 0u);
    bl = build_blob(blob, RIP, 1u, recs);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, bl, 4u, &mops, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_BAD_RESERVED); ++neg;

    /* 9. Negative: non-zero src / src2 rejected */
    mk_rec(recs[0], WAFEX_CIR3_OP_LOAD_TLS, 8u, 0u, 1u, 0u, 0u, 0u, 0u);
    bl = build_blob(blob, RIP, 1u, recs);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, bl, 4u, &mops, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_BAD_OPERAND && mem.writes == 0); ++neg;

    printf("H3_W356_FS_GS_TLS_LOAD_PASS pos=%d neg=%d zero_writes=1\n", pos, neg);
    return 0;
}
