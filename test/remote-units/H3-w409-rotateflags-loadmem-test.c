// SPDX-License-Identifier: MIT
// H3 W409: executable tests for WAFEX_CIR3_OP_ROTATE_FLAGS (67u) matching
// ShiftFlagOps.cpp:215-270 across w=1|2|4|8, ROL/ROR, imm & reg counts,
// zero-count preservation, and strict validator rejections.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ColdIR2BExecute.h"
#include "SnapshotFrame.h"

static void wr16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void wr32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void wr64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint8_t nzcv_byte(const uint8_t *f) { return f[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET]; }
static uint32_t get_n(const uint8_t *f) { return (uint32_t)((nzcv_byte(f) >> 7) & 1u); }
static uint32_t get_z(const uint8_t *f) { return (uint32_t)((nzcv_byte(f) >> 6) & 1u); }
static uint32_t get_c_raw(const uint8_t *f) { return (uint32_t)((nzcv_byte(f) >> 5) & 1u); }
static uint32_t get_v(const uint8_t *f) { return (uint32_t)((nzcv_byte(f) >> 4) & 1u); }

static size_t init_hdr(uint8_t *buf, uint64_t entry, uint64_t ft, uint32_t recs) {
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

static void emit_rec(uint8_t *buf, uint32_t idx, uint8_t op, uint8_t width,
                     uint8_t dst, uint8_t src, uint8_t src2, uint8_t fm,
                     uint16_t rsv, uint64_t imm) {
  uint8_t *r = buf + (size_t)WAFEX_CIR3_HEADER_BYTES + (size_t)idx * (size_t)WAFEX_CIR3_RECORD_BYTES;
  r[0] = op; r[1] = width; r[2] = dst; r[3] = src; r[4] = src2; r[5] = fm;
  wr16(r + 6, rsv);
  wr64(r + 8, imm);
}

static uint64_t wmask(uint8_t w) {
  return (w == 1u) ? 0xffULL : (w == 2u) ? 0xffffULL : (w == 4u) ? 0xffffffffULL : ~0ULL;
}

static void seed_frame(uint8_t *f, uint64_t rip, uint64_t r0, uint64_t r1,
                       uint8_t nzcv_b3, uint32_t pf, uint32_t af) {
  memset(f, 0, SnapshotFrameSize);
  wr64(f + SnapshotRip, rip);
  wr64(f + SnapshotGpr + 0u * 8u, r0);
  wr64(f + SnapshotGpr + 1u * 8u, r1);
  f[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = nzcv_b3;
  wr32(f + SnapshotParity, pf);
  wr32(f + SnapshotAux, af);
}

static void test_rotate_flags_exec(void) {
  const uint64_t pc = 0x601000ULL;
  const uint8_t widths[4] = {1u, 2u, 4u, 8u};
  for (unsigned wi = 0; wi < 4u; ++wi) {
    const uint8_t w = widths[wi];
    const uint32_t wbits = (uint32_t)w * 8u;
    const uint64_t m = wmask(w);
    const uint64_t cnt_mask = (w == 8u) ? 63ULL : 31ULL;
    const uint64_t test_vals[4] = {
      0ULL,
      1ULL,
      (1ULL << (wbits - 1u)),
      (1ULL << (wbits - 1u)) | (1ULL << (wbits - 2u)) | 1ULL,
    };
    const uint64_t counts[4] = {0ULL, 1ULL, 5ULL, cnt_mask + 1ULL};

    for (unsigned dir = 0; dir < 2u; ++dir) {
      const uint8_t is_ror = (uint8_t)dir;
      const uint8_t base_fm = is_ror ? 0x20u : 0x00u;

      uint8_t reg_buf[256];
      const size_t reg_len = init_hdr(reg_buf, pc, pc + 4u, 1u);
      emit_rec(reg_buf, 0u, (uint8_t)WAFEX_CIR3_OP_ROTATE_FLAGS, w, 0u, 0u, 1u, base_fm, 0u, 0u);

      for (unsigned vi = 0; vi < 4u; ++vi) {
        const uint64_t val = test_vals[vi] | (~m & 0xdeadbeef00000000ULL);
        const uint64_t r = val & m;
        for (unsigned ci = 0; ci < 4u; ++ci) {
          uint8_t frame[SnapshotFrameSize];
          WafexColdIR2BResult res = {0};
          const uint8_t init_nzcv = 0xf0u;
          seed_frame(frame, pc, val, counts[ci], init_nzcv, 0x3cu, 0x10u);
          assert(WafexColdIR2BExecute(frame, sizeof(frame), reg_buf, reg_len, 4u, NULL, &res) == 1);
          assert(rd32(frame + SnapshotParity) == 0x3cu && rd32(frame + SnapshotAux) == 0x10u);
          if ((counts[ci] & cnt_mask) == 0ULL) {
            assert(nzcv_byte(frame) == init_nzcv);
          } else {
            const uint32_t exp_cf = is_ror ? (uint32_t)((r >> (wbits - 1u)) & 1u)
                                           : (uint32_t)(r & 1u);
            const uint32_t exp_of = is_ror
                ? (uint32_t)(((r >> (wbits - 1u)) ^ (r >> (wbits - 2u))) & 1u)
                : (uint32_t)((r ^ (r >> (wbits - 1u))) & 1u);
            assert(get_n(frame) == 1u && get_z(frame) == 1u);
            assert(get_c_raw(frame) == (exp_cf ^ 1u));
            assert(get_v(frame) == exp_of);
          }
        }
      }

      uint8_t imm_buf[256];
      const size_t imm_len = init_hdr(imm_buf, pc, pc + 4u, 1u);
      emit_rec(imm_buf, 0u, (uint8_t)WAFEX_CIR3_OP_ROTATE_FLAGS, w, 0u, 0u, 0u,
               (uint8_t)(base_fm | WAFEX_CIR3_FM_IMM_MODE), 0u, 1u);
      uint8_t frame[SnapshotFrameSize];
      WafexColdIR2BResult res = {0};
      const uint64_t r = test_vals[2] & m;
      seed_frame(frame, pc, r, 0u, 0x00u, 0x11u, 0x00u);
      assert(WafexColdIR2BExecute(frame, sizeof(frame), imm_buf, imm_len, 4u, NULL, &res) == 1);
      const uint32_t exp_cf = is_ror ? 1u : 0u;
      const uint32_t exp_of = 1u;
      assert(get_n(frame) == 0u && get_z(frame) == 0u);
      assert(get_c_raw(frame) == (exp_cf ^ 1u) && get_v(frame) == exp_of);
      assert(rd32(frame + SnapshotParity) == 0x11u && rd32(frame + SnapshotAux) == 0x00u);
    }
  }
}

static void test_rotate_flags_rejects(void) {
  const uint64_t pc = 0x602000ULL;
  uint8_t frame[SnapshotFrameSize];
  uint8_t buf[256];
  WafexColdIR2BResult res = {0};
  const size_t len = init_hdr(buf, pc, pc + 4u, 1u);

  seed_frame(frame, pc, 1u, 1u, 0u, 0u, 0u);
  emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_ROTATE_FLAGS, 3u, 0u, 0u, 1u, 0u, 0u, 0u);
  assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 4u, NULL, &res) == 0);
  assert(res.status == (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH);

  emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_ROTATE_FLAGS, 8u, 0u, 0u, 1u, 0x02u, 0u, 0u);
  assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 4u, NULL, &res) == 0);
  assert(res.status == (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE);

  emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_ROTATE_FLAGS, 8u, 2u, 0u, 1u, 0u, 0u, 0u);
  assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 4u, NULL, &res) == 0);
  assert(res.status == (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND);

  emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_ROTATE_FLAGS, 8u, 0u, 0u, 1u, 0u, 1u, 0u);
  assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 4u, NULL, &res) == 0);
  assert(res.status == (uint32_t)WAFEX_CIR3_ERR_BAD_RESERVED);

  emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_ROTATE_FLAGS, 8u, 0u, 0u, 1u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 1u);
  assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 4u, NULL, &res) == 0);
  assert(res.status == (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND);

  emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_ROTATE_FLAGS, 4u, 0u, 0u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 32u);
  assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 4u, NULL, &res) == 0);
  assert(res.status == (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND);

  emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_ROTATE_FLAGS, 8u, 0u, 0u, 1u, 0u, 0u, 5u);
  assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 4u, NULL, &res) == 0);
  assert(res.status == (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND);

  emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_ROTATE_FLAGS, 8u, 0u, 16u, 1u, 0u, 0u, 0u);
  assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 4u, NULL, &res) == 0);
  assert(res.status == (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP);
}

int main(void) {
  test_rotate_flags_exec();
  test_rotate_flags_rejects();
  puts("PASS: H3-w409-rotateflags-loadmem-test (op67 w=1/2/4/8 ROL/ROR imm/reg cnt0_preserve strict_reject=8)");
  return 0;
}
