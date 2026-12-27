// SPDX-License-Identifier: MIT
// H3 W445 unit test:
//   Verifies executor-side differential for ColdIR2BExport ShiftDstSlot/ShiftWidth
//   stale-truncation fixes:
//     1) Narrow ShiftNzcv(w=1) into temp slot r16 -> 64-bit Add into r16 ->
//        StoreRegister(rax, i64Bit, r16): fixed exporter invalidates ShiftDstSlot
//        on Add and emits Copy(w=8), preserving all 64 bits; pre-fix emitted Copy(w=1),
//        failing executor width validation (WAFEX_CIR3_ERR_BAD_WIDTH).
//     2) 64-bit Add(r16) -> pure 32-bit Shr(r19, 4, ShSetsFlag=false) ->
//        StoreRegister(rax, i64Bit, r16): fixed exporter leaves ShiftDstSlot unset
//        and emits Copy(w=8); pre-fix poisoned ShiftDstSlot=r16, ShiftWidth=4 and
//        truncated rax to 32 bits.
//     3) Narrow ShiftNzcv(w=1, dst=r16) zero-extends cleanly to Copy(w=4, rax, r16).
//     4) CIR4 block-boundary & temp_pred sanity check (non-mutating predicate).
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cir/ColdIR2BExecute.h"
#include "SnapshotFrame.h"

static void wr16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void wr32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void wr64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static size_t init_hdr3(uint8_t *buf, uint64_t entry, uint64_t ft, uint32_t recs) {
  const size_t total = (size_t)WAFEX_CIR3_HEADER_BYTES + (size_t)recs * (size_t)WAFEX_CIR3_RECORD_BYTES;
  memset(buf, 0, total);
  buf[0] = 'C'; buf[1] = 'I'; buf[2] = 'R'; buf[3] = '3';
  wr32(buf + 4, (uint32_t)total);
  wr64(buf + 8, entry);
  wr64(buf + 16, ft);
  buf[32] = (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE;
  wr16(buf + 34, 3u);
  wr32(buf + 36, recs);
  return total;
}

static size_t init_hdr4(uint8_t *buf, uint64_t entry, uint8_t nblk, uint8_t max_steps, uint32_t recs) {
  const size_t total = (size_t)WAFEX_CIR4_HEADER_BYTES +
                       (size_t)nblk * (size_t)WAFEX_CIR4_BLOCK_BYTES +
                       (size_t)recs * (size_t)WAFEX_CIR3_RECORD_BYTES;
  memset(buf, 0, total);
  buf[0] = 'C'; buf[1] = 'I'; buf[2] = 'R'; buf[3] = '4';
  wr32(buf + 4, (uint32_t)total);
  wr64(buf + 8, entry);
  buf[16] = nblk;
  buf[17] = max_steps;
  buf[18] = (uint8_t)WAFEX_CIR4_HDR_FLAG_SAFE_PRED;
  wr32(buf + 20, recs);
  return total;
}

static void emit_blk4(uint8_t *buf, uint32_t idx, uint16_t rec_start, uint16_t rec_count,
                      uint8_t term, uint8_t cond, uint8_t edge_flags, uint8_t insns,
                      uint64_t ft, uint64_t tk) {
  uint8_t *b = buf + (size_t)WAFEX_CIR4_HEADER_BYTES + (size_t)idx * (size_t)WAFEX_CIR4_BLOCK_BYTES;
  wr16(b + 0, rec_start);
  wr16(b + 2, rec_count);
  b[4] = term;
  b[5] = cond;
  b[6] = edge_flags;
  b[7] = insns;
  wr64(b + 8, ft);
  wr64(b + 16, tk);
}

static void emit_rec_at(uint8_t *base, uint32_t idx, uint8_t op, uint8_t w,
                        uint8_t d, uint8_t s, uint8_t s2, uint8_t fm,
                        uint16_t rsv, uint64_t imm) {
  uint8_t *r = base + (size_t)idx * (size_t)WAFEX_CIR3_RECORD_BYTES;
  r[0] = op; r[1] = w; r[2] = d; r[3] = s; r[4] = s2; r[5] = fm;
  wr16(r + 6, rsv); wr64(r + 8, imm);
}

static void emit_rec(uint8_t *buf, uint32_t idx, uint8_t op, uint8_t w,
                     uint8_t d, uint8_t s, uint8_t s2, uint8_t fm,
                     uint16_t rsv, uint64_t imm) {
  emit_rec_at(buf + (size_t)WAFEX_CIR3_HEADER_BYTES, idx, op, w, d, s, s2, fm, rsv, imm);
}

int main(void) {
  const uint64_t kEntry = 0x1000ULL, kFt = 0x100cULL;
  const uint64_t kBigVal = 0x123456789abcdef0ULL;
  uint8_t buf[512], frame[SnapshotFrameSize];
  WafexColdIR2BResult res;

  /* 1. Narrow ShiftNzcv(w=1, dst=16) -> 64-bit Add(16, 16, rbx) -> StoreRegister(rax, 16). */
  {
    size_t len = init_hdr3(buf, kEntry, kFt, 3u);
    emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_SHIFT_NZCV, 1u, 16u, 1u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 1u);
    emit_rec(buf, 1u, (uint8_t)WAFEX_CIR3_OP_ADD, 8u, 16u, 16u, 3u, 0u, 0u, 0u);
    /* Fixed exporter emits Copy(w=8). */
    emit_rec(buf, 2u, (uint8_t)WAFEX_CIR3_OP_COPY, 8u, 0u, 16u, 0u, 0u, 0u, 0u);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 1u * 8u, 0x05ULL); /* 0x05 << 1 = 0x0a */
    wr64(frame + SnapshotGpr + 3u * 8u, kBigVal);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, SnapshotFrameSize, buf, len, 8u, NULL, &res) == 1);
    assert(rd64(frame + SnapshotGpr + 0u * 8u) == kBigVal + 0x0aULL);

    /* Contrast: pre-fix stale ShiftWidth=1 emits Copy(w=1), which fails executor width check. */
    emit_rec(buf, 2u, (uint8_t)WAFEX_CIR3_OP_COPY, 1u, 0u, 16u, 0u, 0u, 0u, 0u);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 1u * 8u, 0x05ULL);
    wr64(frame + SnapshotGpr + 3u * 8u, kBigVal);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, SnapshotFrameSize, buf, len, 8u, NULL, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_BAD_WIDTH);
  }

  /* 2. 64-bit Add(16) -> pure 32-bit Shr(19, rdx, 4) -> StoreRegister(rax, 16). */
  {
    size_t len = init_hdr3(buf, kEntry, kFt, 3u);
    emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_ADD, 8u, 16u, 1u, 3u, (uint8_t)WAFEX_CIR3_FM_WRITE_NZCV, 0u, 0u);
    emit_rec(buf, 1u, (uint8_t)WAFEX_CIR3_OP_SHR, 4u, 19u, 2u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 4u);
    /* Fixed exporter emits Copy(w=8). */
    emit_rec(buf, 2u, (uint8_t)WAFEX_CIR3_OP_COPY, 8u, 0u, 16u, 0u, 0u, 0u, 0u);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 1u * 8u, kBigVal);
    wr64(frame + SnapshotGpr + 2u * 8u, 0x100ULL);
    wr64(frame + SnapshotGpr + 3u * 8u, 0x10ULL);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, SnapshotFrameSize, buf, len, 8u, NULL, &res) == 1);
    assert(rd64(frame + SnapshotGpr + 0u * 8u) == kBigVal + 0x10ULL);

    /* Contrast: pre-fix poisoned ShiftDstSlot=16, ShiftWidth=4 emits Copy(w=4), truncating high 32 bits. */
    emit_rec(buf, 2u, (uint8_t)WAFEX_CIR3_OP_COPY, 4u, 0u, 16u, 0u, 0u, 0u, 0u);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 1u * 8u, kBigVal);
    wr64(frame + SnapshotGpr + 2u * 8u, 0x100ULL);
    wr64(frame + SnapshotGpr + 3u * 8u, 0x10ULL);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, SnapshotFrameSize, buf, len, 8u, NULL, &res) == 1);
    assert(rd64(frame + SnapshotGpr + 0u * 8u) == ((kBigVal + 0x10ULL) & 0xffffffffULL));
  }

  /* 3. Direct narrow ShiftNzcv(w=1, dst=16) zero-extends cleanly to Copy(w=4, rax, 16). */
  {
    size_t len = init_hdr3(buf, kEntry, kFt, 2u);
    emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_SHIFT_NZCV, 1u, 16u, 1u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 2u);
    emit_rec(buf, 1u, (uint8_t)WAFEX_CIR3_OP_COPY, 4u, 0u, 16u, 0u, 0u, 0u, 0u);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 1u * 8u, 0x1ffULL);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, SnapshotFrameSize, buf, len, 8u, NULL, &res) == 1);
    assert(rd64(frame + SnapshotGpr + 0u * 8u) == 0xfcULL);
  }

  /* 4. CIR4 temp_pred (0x04) evaluates strictly locally without mutating live guest NZCV. */
  {
    size_t len = init_hdr4(buf, kEntry, 2u, 4u, 2u);
    uint8_t *rbase = buf + (size_t)WAFEX_CIR4_HEADER_BYTES + 2u * (size_t)WAFEX_CIR4_BLOCK_BYTES;
    emit_blk4(buf, 0u, 0u, 1u, (uint8_t)WAFEX_CIR3_TERM_DIRECT_JCC, 4u /* EQ */,
              (uint8_t)(WAFEX_CIR4_EDGE_TK_INTERNAL | WAFEX_CIR4_EDGE_TEMP_PRED),
              1u, 0x2000ULL, 1ULL);
    emit_blk4(buf, 1u, 1u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 0u, 1u, 0x3000ULL, 0ULL);
    emit_rec_at(rbase, 0u, (uint8_t)WAFEX_CIR3_OP_SUB, 8u, 0u, 1u, 0u,
                (uint8_t)(WAFEX_CIR3_FM_DISCARD_DST | WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_IMM_MODE), 0u, 7ULL);
    emit_rec_at(rbase, 1u, (uint8_t)WAFEX_CIR3_OP_CONST, 4u, 0u, 0u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 0x55ULL);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 1u * 8u, 7ULL); /* matches imm -> takes block 1 */
    frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = 0x80u; /* SF=1, ZF=0, CF=1(inv=0), OF=0 */
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, SnapshotFrameSize, buf, len, 8u, NULL, &res) == 1);
    assert(res.next_rip == 0x3000ULL && rd64(frame + SnapshotGpr + 0u * 8u) == 0x55ULL);
    assert(frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] == 0x80u); /* live NZCV preserved */
  }

  printf("PASS H3-w445-cir-final-soundness-test\n");
  return 0;
}
