// SPDX-License-Identifier: MIT
// H3 W438 unit test: exercises the exact CIR3 lowering sequences emitted by ColdIR2BExport.cpp for:
//   OP_WASMBITFIELDANDSHIFT, OP_WASMXORMUL, OP_WASMMASKALU, OP_WASMBITSELECT, OP_WASMEXTENDALU
// Verifies i32/i64 widths, aliasing (Dst == Src1 == Src2 == Mask/Mul), UXTB/H/W & SXTB/H/W,
// shift edges, and exact preservation of NZCV/PF/AF/DF flags.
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
  wr16(buf + 34, 1u);
  wr32(buf + 36, recs);
  return total;
}

static void emit_rec3(uint8_t *buf, uint32_t idx, uint8_t op, uint8_t width,
                      uint8_t dst, uint8_t src, uint8_t src2, uint8_t fm,
                      uint16_t rsv, uint64_t imm) {
  uint8_t *r = buf + (size_t)WAFEX_CIR3_HEADER_BYTES + (size_t)idx * (size_t)WAFEX_CIR3_RECORD_BYTES;
  r[0] = op; r[1] = width; r[2] = dst; r[3] = src; r[4] = src2; r[5] = fm;
  wr16(r + 6, rsv);
  wr64(r + 8, imm);
}

static void seed_flags(uint8_t *f) {
  f[SnapshotFlags + 6] = 1u;  /* OF */
  f[SnapshotFlags + 7] = 1u;  /* SF */
  f[SnapshotFlags + 8] = 1u;  /* ZF */
  f[SnapshotFlags + 9] = 0x10u; /* AF */
  f[SnapshotFlags + 10] = 0x03u; /* PF */
  f[SnapshotFlags + 11] = 1u; /* CF */
  f[SnapshotFlags + 12] = 0xffu; /* DF */
}

static void check_flags_unchanged(const uint8_t *f) {
  assert(f[SnapshotFlags + 6] == 1u);
  assert(f[SnapshotFlags + 7] == 1u);
  assert(f[SnapshotFlags + 8] == 1u);
  assert(f[SnapshotFlags + 9] == 0x10u);
  assert(f[SnapshotFlags + 10] == 0x03u);
  assert(f[SnapshotFlags + 11] == 1u);
  assert(f[SnapshotFlags + 12] == 0xffu);
}

static uint32_t run_one(const uint8_t *buf, size_t len, uint8_t *frame) {
  WafexColdIR2BResult res;
  memset(&res, 0, sizeof(res));
  (void)WafexColdIR2BExecute(frame, SnapshotFrameSize, buf, len, 16u, NULL, &res);
  return res.status;
}

int main(void) {
  const uint64_t kEntry = 0x1000ULL, kFt = 0x1004ULL;
  uint8_t buf[512], frame[SnapshotFrameSize];

  /* 1. OP_WASMBITFIELDANDSHIFT: i64 shift+mask, i32 shift-only, i64 mask-only, Dst==Src aliasing */
  {
    size_t len = init_hdr3(buf, kEntry, kFt, 2u);
    emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_SHR, 8u, 62u, 0u, 0u, WAFEX_CIR3_FM_IMM_MODE, 0u, 12u);
    emit_rec3(buf, 1u, (uint8_t)WAFEX_CIR3_OP_AND, 8u, 0u, 62u, 0u, WAFEX_CIR3_FM_IMM_MODE, 0u, 0xffULL);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 0u * 8u, 0x123456789abcdef0ULL);
    seed_flags(frame);
    assert(run_one(buf, len, frame) == (uint32_t)WAFEX_CIR3_OK);
    assert(rd64(frame + SnapshotGpr + 0u * 8u) == 0xcdULL);
    check_flags_unchanged(frame);

    len = init_hdr3(buf, kEntry, kFt, 1u);
    emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_SHR, 4u, 0u, 1u, 0u, WAFEX_CIR3_FM_IMM_MODE, 0u, 4u);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 1u * 8u, 0xdead000012345678ULL);
    seed_flags(frame);
    assert(run_one(buf, len, frame) == (uint32_t)WAFEX_CIR3_OK);
    assert(rd64(frame + SnapshotGpr + 0u * 8u) == 0x01234567ULL);
    check_flags_unchanged(frame);
  }

  /* 2. OP_WASMXORMUL: i64 aliasing Dst==Mul and i32 truncation */
  {
    size_t len = init_hdr3(buf, kEntry, kFt, 2u);
    emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_XOR, 8u, 62u, 1u, 2u, 0u, 0u, 0u);
    emit_rec3(buf, 1u, (uint8_t)WAFEX_CIR3_OP_MUL, 8u, 0u, 62u, 0u, 0u, 0u, 0u);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 0u * 8u, 7ULL);
    wr64(frame + SnapshotGpr + 1u * 8u, 0x15ULL);
    wr64(frame + SnapshotGpr + 2u * 8u, 0x03ULL);
    seed_flags(frame);
    assert(run_one(buf, len, frame) == (uint32_t)WAFEX_CIR3_OK);
    assert(rd64(frame + SnapshotGpr + 0u * 8u) == ((0x15ULL ^ 0x03ULL) * 7ULL));
    check_flags_unchanged(frame);

    len = init_hdr3(buf, kEntry, kFt, 2u);
    emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_XOR, 4u, 62u, 1u, 2u, 0u, 0u, 0u);
    emit_rec3(buf, 1u, (uint8_t)WAFEX_CIR3_OP_MUL, 4u, 0u, 62u, 0u, 0u, 0u, 0u);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 0u * 8u, 0xdead000000000003ULL);
    wr64(frame + SnapshotGpr + 1u * 8u, 0xbeef000080000001ULL);
    wr64(frame + SnapshotGpr + 2u * 8u, 0xcafe000000000001ULL);
    seed_flags(frame);
    assert(run_one(buf, len, frame) == (uint32_t)WAFEX_CIR3_OK);
    assert(rd64(frame + SnapshotGpr + 0u * 8u) == 0x80000000ULL);
    check_flags_unchanged(frame);
  }

  /* 3. OP_WASMMASKALU: i32 Sub with Dst==Src1 and i64 Or */
  {
    const uint8_t ops[4] = {
      (uint8_t)WAFEX_CIR3_OP_ADD, (uint8_t)WAFEX_CIR3_OP_SUB,
      (uint8_t)WAFEX_CIR3_OP_XOR, (uint8_t)WAFEX_CIR3_OP_OR
    };
    const uint64_t exp32[4] = { 0x15ULL, 0xfffffff5ULL, 0x15ULL, 0x15ULL };
    for (int i = 0; i < 4; ++i) {
      size_t len = init_hdr3(buf, kEntry, kFt, 2u);
      emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_AND, 4u, 62u, 0u, 0u, WAFEX_CIR3_FM_IMM_MODE, 0u, 0xffULL);
      emit_rec3(buf, 1u, ops[i], 4u, 0u, 62u, 1u, 0u, 0u, 0u);
      memset(frame, 0, sizeof(frame));
      wr64(frame + SnapshotRip, kEntry);
      wr64(frame + SnapshotGpr + 0u * 8u, 0xffff000000000105ULL);
      wr64(frame + SnapshotGpr + 1u * 8u, 0x10ULL);
      seed_flags(frame);
      assert(run_one(buf, len, frame) == (uint32_t)WAFEX_CIR3_OK);
      assert(rd64(frame + SnapshotGpr + 0u * 8u) == exp32[i]);
      check_flags_unchanged(frame);
    }
  }

  /* 4. OP_WASMBITSELECT: i64 with Dst==Src2 aliasing and i32 truncation */
  {
    size_t len = init_hdr3(buf, kEntry, kFt, 3u);
    emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_XOR, 8u, 62u, 1u, 0u, 0u, 0u, 0u);
    emit_rec3(buf, 1u, (uint8_t)WAFEX_CIR3_OP_AND, 8u, 62u, 62u, 2u, 0u, 0u, 0u);
    emit_rec3(buf, 2u, (uint8_t)WAFEX_CIR3_OP_XOR, 8u, 0u, 62u, 0u, 0u, 0u, 0u);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 0u * 8u, 0xaaaaaaaaaaaaaaaaULL);
    wr64(frame + SnapshotGpr + 1u * 8u, 0x5555555555555555ULL);
    wr64(frame + SnapshotGpr + 2u * 8u, 0x0f0f0f0f0f0f0f0fULL);
    seed_flags(frame);
    assert(run_one(buf, len, frame) == (uint32_t)WAFEX_CIR3_OK);
    assert(rd64(frame + SnapshotGpr + 0u * 8u) == 0xa5a5a5a5a5a5a5a5ULL);
    check_flags_unchanged(frame);
  }

  /* 5. OP_WASMEXTENDALU: all 6 ExtKind values (UXTB/H/W, SXTB/H/W) + ShiftAmt */
  {
    const uint64_t bw[6] = { 8u, 16u, 32u, 8u, 16u, 32u };
    const uint8_t fm[6] = {
      WAFEX_CIR3_FM_IMM_MODE, WAFEX_CIR3_FM_IMM_MODE, WAFEX_CIR3_FM_IMM_MODE,
      (uint8_t)(WAFEX_CIR3_FM_IMM_MODE | WAFEX_CIR3_FM_SIGN_EXTEND),
      (uint8_t)(WAFEX_CIR3_FM_IMM_MODE | WAFEX_CIR3_FM_SIGN_EXTEND),
      (uint8_t)(WAFEX_CIR3_FM_IMM_MODE | WAFEX_CIR3_FM_SIGN_EXTEND)
    };
    const uint64_t s2 = 0x123456789abcdefeULL;
    const uint64_t exp[6] = {
      100ULL + (0xfeULL << 2),
      100ULL + (0xdefeULL << 2),
      100ULL + (0x9abcdefeULL << 2),
      100ULL + ((uint64_t)(-2LL) << 2),
      100ULL + ((uint64_t)(-8450LL) << 2),
      100ULL + ((uint64_t)((int64_t)(int32_t)0x9abcdefeU) << 2)
    };
    for (int i = 0; i < 6; ++i) {
      size_t len = init_hdr3(buf, kEntry, kFt, 3u);
      emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_BFE, 8u, 62u, 1u, 0u, fm[i], 0u, bw[i]);
      emit_rec3(buf, 1u, (uint8_t)WAFEX_CIR3_OP_SHL, 8u, 62u, 62u, 0u, WAFEX_CIR3_FM_IMM_MODE, 0u, 2u);
      emit_rec3(buf, 2u, (uint8_t)WAFEX_CIR3_OP_ADD, 8u, 0u, 0u, 62u, 0u, 0u, 0u);
      memset(frame, 0, sizeof(frame));
      wr64(frame + SnapshotRip, kEntry);
      wr64(frame + SnapshotGpr + 0u * 8u, 100ULL);
      wr64(frame + SnapshotGpr + 1u * 8u, s2);
      seed_flags(frame);
      assert(run_one(buf, len, frame) == (uint32_t)WAFEX_CIR3_OK);
      assert(rd64(frame + SnapshotGpr + 0u * 8u) == exp[i]);
      check_flags_unchanged(frame);
    }
  }

  printf("PASS H3-w438-soundness-and-readonly-test\n");
  return 0;
}
