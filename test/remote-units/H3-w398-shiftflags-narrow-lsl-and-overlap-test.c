// SPDX-License-Identifier: MIT
// H3 W398: regression test for narrow LSL OP_SHIFT_FLAGS with masked ShiftNzcv
// res_slot, plus overlapping multi-store rollback and load-after-store rejection.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ColdIR2BExecute.h"
#include "SnapshotFrame.h"

static void wr16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void wr32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void wr64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static uint8_t nzcv_byte(const uint8_t *f) { return f[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET]; }
static uint32_t get_cf(const uint8_t *f) { return (uint32_t)(((nzcv_byte(f) >> 5) & 1u) ^ 1u); }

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

struct TestMem {
  uint64_t base;
  uint8_t page[4096];
  uint32_t fail_write_at;
  uint32_t write_calls;
};

static int mem_read(void *ctx, uint64_t addr, uint8_t w, uint64_t *out) {
  struct TestMem *m = (struct TestMem *)ctx;
  if (addr < m->base || addr - m->base + w > sizeof(m->page)) return -1;
  uint64_t v = 0;
  memcpy(&v, m->page + (addr - m->base), w);
  *out = v;
  return 0;
}

static int mem_probe(void *ctx, uint64_t addr, uint8_t w) {
  struct TestMem *m = (struct TestMem *)ctx;
  if (addr < m->base || addr - m->base + w > sizeof(m->page)) return -1;
  return 0;
}

static int mem_write(void *ctx, uint64_t addr, uint8_t w, uint64_t val) {
  struct TestMem *m = (struct TestMem *)ctx;
  m->write_calls += 1u;
  if (m->fail_write_at != 0u && m->write_calls == m->fail_write_at) return -1;
  if (addr < m->base || addr - m->base + w > sizeof(m->page)) return -1;
  memcpy(m->page + (addr - m->base), &val, w);
  return 0;
}

int main(void) {
  const uint64_t kEntry = 0x400000ULL;
  uint8_t blob[WAFEX_CIR3_HEADER_BYTES + 4u * WAFEX_CIR3_RECORD_BYTES];
  uint8_t frame[SnapshotExtendedSize];
  WafexColdIR2BResult res;
  const uint16_t kRsv = 0x0002u; // res_slot=0, pf_slot=2
  size_t len;

  // 1. Narrow 8-bit LSL with width-masked res_val=0x00 (from ShiftNzcv):
  //    src1=0x80, cnt=1 -> CF must be 1 (not 0 from (0x00 >> 8)).
  len = init_hdr(blob, kEntry, kEntry + 4u, 1u);
  emit_rec(blob, 0u, (uint8_t)WAFEX_CIR3_OP_SHIFT_FLAGS, 1u, 9u, 3u, 1u, 0x02u, kRsv, 0u);
  memset(frame, 0, sizeof(frame));
  wr64(frame + SnapshotRip, kEntry);
  wr64(frame + SnapshotGpr + 3u * 8u, 0x80ULL);
  wr64(frame + SnapshotGpr + 0u * 8u, 0x00ULL);
  wr64(frame + SnapshotGpr + 1u * 8u, 1ULL);
  memset(&res, 0, sizeof(res));
  assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 1);
  assert(get_cf(frame) == 1u);

  // 2. Narrow 8-bit LSL with cnt==8, src1=0x01, masked res_val=0x00 -> CF==1.
  memset(frame, 0, sizeof(frame));
  wr64(frame + SnapshotRip, kEntry);
  wr64(frame + SnapshotGpr + 3u * 8u, 0x01ULL);
  wr64(frame + SnapshotGpr + 0u * 8u, 0x00ULL);
  wr64(frame + SnapshotGpr + 1u * 8u, 8ULL);
  memset(&res, 0, sizeof(res));
  assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 1);
  assert(get_cf(frame) == 1u);

  // 3. Narrow 8-bit LSL with cnt==9 (> wbits), src1=0xff, res_val=0x00 -> CF==0.
  memset(frame, 0, sizeof(frame));
  wr64(frame + SnapshotRip, kEntry);
  wr64(frame + SnapshotGpr + 3u * 8u, 0xffULL);
  wr64(frame + SnapshotGpr + 0u * 8u, 0x00ULL);
  wr64(frame + SnapshotGpr + 1u * 8u, 9ULL);
  memset(&res, 0, sizeof(res));
  assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 1);
  assert(get_cf(frame) == 0u);

  // 4. Narrow 16-bit LSL with masked res_val=0x0000: src1=0x8000, cnt=1 -> CF==1; cnt=17 -> CF==0.
  len = init_hdr(blob, kEntry, kEntry + 4u, 1u);
  emit_rec(blob, 0u, (uint8_t)WAFEX_CIR3_OP_SHIFT_FLAGS, 2u, 9u, 3u, 1u, 0x02u, kRsv, 0u);
  memset(frame, 0, sizeof(frame));
  wr64(frame + SnapshotRip, kEntry);
  wr64(frame + SnapshotGpr + 3u * 8u, 0x8000ULL);
  wr64(frame + SnapshotGpr + 0u * 8u, 0x0000ULL);
  wr64(frame + SnapshotGpr + 1u * 8u, 1ULL);
  memset(&res, 0, sizeof(res));
  assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 1);
  assert(get_cf(frame) == 1u);

  memset(frame, 0, sizeof(frame));
  wr64(frame + SnapshotRip, kEntry);
  wr64(frame + SnapshotGpr + 3u * 8u, 0xffffULL);
  wr64(frame + SnapshotGpr + 0u * 8u, 0x0000ULL);
  wr64(frame + SnapshotGpr + 1u * 8u, 17ULL);
  memset(&res, 0, sizeof(res));
  assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, NULL, &res) == 1);
  assert(get_cf(frame) == 0u);

  // 5. Partially overlapping multi-store rollback: [base+0x100,8], [base+0x104,8], fault on 3rd store.
  struct TestMem tm;
  memset(&tm, 0, sizeof(tm));
  tm.base = 0x500000ULL;
  for (uint32_t i = 0; i < 16u; ++i) tm.page[0x100u + i] = (uint8_t)(0xa0u + i);
  uint8_t orig[16];
  memcpy(orig, tm.page + 0x100u, sizeof(orig));
  tm.fail_write_at = 3u;
  WafexColdIRMemOps ops = {&tm, mem_read, mem_probe, mem_write};

  len = init_hdr(blob, kEntry, kEntry + 4u, 3u);
  emit_rec(blob, 0u, (uint8_t)WAFEX_CIR3_OP_STORE, 8u, 0u, 7u, 0u, 0x01u, 0u, 0x100ULL);
  emit_rec(blob, 1u, (uint8_t)WAFEX_CIR3_OP_STORE, 8u, 0u, 7u, 1u, 0x01u, 0u, 0x104ULL);
  emit_rec(blob, 2u, (uint8_t)WAFEX_CIR3_OP_STORE, 8u, 0u, 7u, 2u, 0x01u, 0u, 0x120ULL);
  memset(frame, 0, sizeof(frame));
  wr64(frame + SnapshotRip, kEntry);
  wr64(frame + SnapshotGpr + 7u * 8u, tm.base);
  wr64(frame + SnapshotGpr + 0u * 8u, 0x1111111111111111ULL);
  wr64(frame + SnapshotGpr + 1u * 8u, 0x2222222222222222ULL);
  wr64(frame + SnapshotGpr + 2u * 8u, 0x3333333333333333ULL);
  memset(&res, 0, sizeof(res));
  assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, &ops, &res) == 0);
  assert(res.status == (uint32_t)WAFEX_CIR3_ERR_MEM_WRITE_FAULT);
  assert(memcmp(tm.page + 0x100u, orig, sizeof(orig)) == 0);

  // 6. Load-after-store partial overlap fails closed with WAFEX_CIR3_ERR_LOAD_AFTER_STORE.
  tm.fail_write_at = 0u;
  tm.write_calls = 0u;
  len = init_hdr(blob, kEntry, kEntry + 4u, 3u);
  emit_rec(blob, 0u, (uint8_t)WAFEX_CIR3_OP_STORE, 8u, 0u, 7u, 0u, 0x01u, 0u, 0x100ULL);
  emit_rec(blob, 1u, (uint8_t)WAFEX_CIR3_OP_STORE, 8u, 0u, 7u, 1u, 0x01u, 0u, 0x104ULL);
  emit_rec(blob, 2u, (uint8_t)WAFEX_CIR3_OP_LOAD, 8u, 3u, 7u, 0u, 0x01u, 0u, 0x100ULL);
  memset(frame, 0, sizeof(frame));
  wr64(frame + SnapshotRip, kEntry);
  wr64(frame + SnapshotGpr + 7u * 8u, tm.base);
  wr64(frame + SnapshotGpr + 0u * 8u, 0x1111111111111111ULL);
  wr64(frame + SnapshotGpr + 1u * 8u, 0x2222222222222222ULL);
  memset(&res, 0, sizeof(res));
  assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 8u, &ops, &res) == 0);
  assert(res.status == (uint32_t)WAFEX_CIR3_ERR_LOAD_AFTER_STORE);
  assert(tm.write_calls == 0u);

  puts("PASS [H3_W398_SHIFTFLAGS_NARROW_LSL_OVERLAP] narrow8_16_lsl_cf=1 overlap_rollback=1 partial_las_rej=1");
  return 0;
}
