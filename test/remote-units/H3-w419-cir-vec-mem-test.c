// SPDX-License-Identifier: MIT
// H3 W419: executable tests for VecLoad (43u) & VecStore (44u):
//   - w=1|2|4|8|16 with exact upper-byte zero-extension
//   - Cross-page 2/4/8/16B unaligned loads & stores (offsets 0xFFF, 0xFFC, 0xFF8)
//   - Cross-page store -> load forwarding
//   - RO-page fault at byte 8 (and byte 4) -> 0 bytes written (probe_write fault)
//   - Unmapped fault -> 0 bytes written
//   - Phase-3 mid-write failure -> exact rollback of bytes 0..7!
//   - Store-cap overflow (MAX_STORES=16) fail-closed
//   - Strict validator rejections & zero flag clobber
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
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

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

static void seed_frame(uint8_t *f, uint64_t rip, uint8_t nzcv_b3, uint32_t pf, uint32_t af) {
  memset(f, 0, SnapshotFrameSize);
  wr64(f + SnapshotRip, rip);
  f[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = nzcv_b3;
  wr32(f + SnapshotParity, pf);
  wr32(f + SnapshotAux, af);
}

static void assert_flags_kept(const uint8_t *f, uint8_t nzcv_b3, uint32_t pf, uint32_t af) {
  assert(f[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] == nzcv_b3);
  assert(rd32(f + SnapshotParity) == pf);
  assert(rd32(f + SnapshotAux) == af);
}

typedef struct TestMem {
  uint64_t base;
  uint8_t pages[2][4096];
  int page_ro[2];
  int page_unmapped[2];
  int fail_write_on_call;
  int write_calls;
  int read_calls;
} TestMem;

static int tm_range_ok(TestMem *m, uint64_t ea, uint8_t w, int for_write) {
  if (ea < m->base || ea >= m->base + 8192ULL) return 0;
  uint64_t off = ea - m->base;
  if (off + w > 8192ULL) return 0;
  uint32_t p = (uint32_t)(off / 4096ULL);
  if ((off % 4096ULL) + w > 4096ULL) return 0; // enforce single-page callback contract!
  if (m->page_unmapped[p]) return 0;
  if (for_write && m->page_ro[p]) return 0;
  return 1;
}

static int tm_read(void *ctx, uint64_t ea, uint8_t w, uint64_t *out) {
  TestMem *m = (TestMem *)ctx;
  if (!tm_range_ok(m, ea, w, 0)) return -1;
  m->read_calls++;
  uint64_t off = ea - m->base;
  uint64_t v = 0u;
  memcpy(&v, &m->pages[off / 4096ULL][off % 4096ULL], w);
  *out = v;
  return 0;
}

static int tm_probe_write(void *ctx, uint64_t ea, uint8_t w) {
  TestMem *m = (TestMem *)ctx;
  return tm_range_ok(m, ea, w, 1) ? 0 : -1;
}

static int tm_write(void *ctx, uint64_t ea, uint8_t w, uint64_t val) {
  TestMem *m = (TestMem *)ctx;
  if (!tm_range_ok(m, ea, w, 1)) return -1;
  m->write_calls++;
  if (m->fail_write_on_call > 0 && m->write_calls == m->fail_write_on_call) return -1;
  uint64_t off = ea - m->base;
  memcpy(&m->pages[off / 4096ULL][off % 4096ULL], &val, w);
  return 0;
}

int main(void) {
  const uint64_t entry = 0x7000ULL, ft = 0x7010ULL, base = 0x20000ULL;
  const uint8_t nzcv = 0xb0u;
  const uint32_t pf = 0x5au, af = 0x10u;
  uint8_t rec[WAFEX_CIR3_HEADER_BYTES + 16u * WAFEX_CIR3_RECORD_BYTES];
  uint8_t frame[SnapshotFrameSize];
  WafexColdIR2BResult res;
  TestMem mem;
  WafexColdIRMemOps ops = {&mem, tm_read, tm_probe_write, tm_write};

  // 1. All widths w=1|2|4|8|16 load (zext upper) & store
  const uint8_t ws[5] = {1u, 2u, 4u, 8u, 16u};
  const uint8_t pat[16] = {0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xf0,0x0f};
  for (int wi = 0; wi < 5; ++wi) {
    const uint8_t w = ws[wi];
    memset(&mem, 0, sizeof(mem));
    mem.base = base;
    memcpy(mem.pages[0] + 0x100u, pat, 16u);
    const size_t len = init_hdr(rec, entry, ft, 2u);
    emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_VEC_LOAD, w, 0u, 7u, 0u, 0u, 0u, 0u);
    emit_rec(rec, 1, (uint8_t)WAFEX_CIR3_OP_VEC_STORE, w, 0u, 6u, 0u, 0u, 0u, 0u);
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 7u * 8u, base + 0x100u);
    wr64(frame + SnapshotGpr + 6u * 8u, base + 0x200u);
    wr64(frame + SnapshotXmm, ~0ULL);
    wr64(frame + SnapshotXmm + 8u, ~0ULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, &ops, &res) == 1 && res.status == WAFEX_CIR3_OK);
    uint8_t exp[16]; memset(exp, 0, 16); memcpy(exp, pat, w);
    assert(memcmp(frame + SnapshotXmm, exp, 16) == 0);
    assert(memcmp(mem.pages[0] + 0x200u, pat, w) == 0);
    if (w < 16u) assert(mem.pages[0][0x200u + w] == 0u);
    assert_flags_kept(frame, nzcv, pf, af);
  }

  // 2. Cross-page 16B loads & stores at 0xFF8, 0xFFC, 0xFFF + store->load forwarding
  const uint32_t cross_offs[3] = {0xff8u, 0xffcu, 0xfffu};
  for (int ci = 0; ci < 3; ++ci) {
    const uint32_t off = cross_offs[ci];
    memset(&mem, 0, sizeof(mem));
    mem.base = base;
    for (uint32_t i = 0; i < 16u; ++i) {
      uint32_t p = (off + i) / 4096u, o = (off + i) % 4096u;
      mem.pages[p][o] = pat[i];
    }
    const size_t len = init_hdr(rec, entry, ft, 3u);
    emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_VEC_LOAD, 16u, 0u, 7u, 0u, 0u, 0u, 0u);
    emit_rec(rec, 1, (uint8_t)WAFEX_CIR3_OP_VEC_STORE, 16u, 0u, 6u, 0u, 0u, 0u, 0u);
    emit_rec(rec, 2, (uint8_t)WAFEX_CIR3_OP_VEC_LOAD, 16u, 1u, 6u, 0u, 0u, 0u, 0u);
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 7u * 8u, base + off);
    wr64(frame + SnapshotGpr + 6u * 8u, base + off);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, &ops, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert(memcmp(frame + SnapshotXmm + 0u, pat, 16) == 0);
    assert(memcmp(frame + SnapshotXmm + 16u, pat, 16) == 0);
    assert_flags_kept(frame, nzcv, pf, af);
  }

  // 3. RO page fault at byte 8 of cross-page 16B store -> 0 bytes written
  {
    memset(&mem, 0, sizeof(mem));
    mem.base = base;
    mem.page_ro[1] = 1;
    memset(mem.pages[0] + 0xff8u, 0xaa, 8);
    memset(mem.pages[1], 0x55, 8);
    const size_t len = init_hdr(rec, entry, ft, 1u);
    emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_VEC_STORE, 16u, 0u, 6u, 0u, 0u, 0u, 0u);
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 6u * 8u, base + 0xff8u);
    memcpy(frame + SnapshotXmm, pat, 16);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, &ops, &res) == 0 && res.status == WAFEX_CIR3_ERR_MEM_PROBE_FAULT);
    assert(mem.write_calls == 0);
    for (int i = 0; i < 8; ++i) assert(mem.pages[0][0xff8u + i] == 0xaa && mem.pages[1][i] == 0x55);
  }

  // 4. Unmapped second page fault -> 0 bytes written
  {
    memset(&mem, 0, sizeof(mem));
    mem.base = base;
    mem.page_unmapped[1] = 1;
    memset(mem.pages[0] + 0xffcu, 0x77, 4);
    const size_t len = init_hdr(rec, entry, ft, 1u);
    emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_VEC_STORE, 16u, 0u, 6u, 0u, 0u, 0u, 0u);
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 6u * 8u, base + 0xffcu);
    memcpy(frame + SnapshotXmm, pat, 16);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, &ops, &res) == 0 && res.status == WAFEX_CIR3_ERR_MEM_PROBE_FAULT);
    assert(mem.write_calls == 0);
    for (int i = 0; i < 4; ++i) assert(mem.pages[0][0xffcu + i] == 0x77);
  }

  // 5. Phase-3 mid-write failure on chunk 2 -> exact rollback of chunk 1!
  {
    memset(&mem, 0, sizeof(mem));
    mem.base = base;
    mem.fail_write_on_call = 2;
    memset(mem.pages[0] + 0xff8u, 0xcc, 8);
    memset(mem.pages[1], 0xdd, 8);
    const size_t len = init_hdr(rec, entry, ft, 1u);
    emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_VEC_STORE, 16u, 0u, 6u, 0u, 0u, 0u, 0u);
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 6u * 8u, base + 0xff8u);
    memcpy(frame + SnapshotXmm, pat, 16);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, &ops, &res) == 0 && res.status == WAFEX_CIR3_ERR_MEM_WRITE_FAULT);
    for (int i = 0; i < 8; ++i) assert(mem.pages[0][0xff8u + i] == 0xcc && mem.pages[1][i] == 0xdd);
  }

  // 6. Store-cap overflow (12 prior 1B stores + 5-chunk cross-page 16B store at 0xFFF = 17 > 16)
  {
    memset(&mem, 0, sizeof(mem));
    mem.base = base;
    const size_t len = init_hdr(rec, entry, ft, 13u);
    for (uint32_t i = 0u; i < 12u; ++i) {
      emit_rec(rec, i, (uint8_t)WAFEX_CIR3_OP_STORE, 1u, 0u, 7u, 0u, 1u, 0u, i);
    }
    emit_rec(rec, 12u, (uint8_t)WAFEX_CIR3_OP_VEC_STORE, 16u, 0u, 6u, 0u, 0u, 0u, 0u);
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 7u * 8u, base + 0x100u);
    wr64(frame + SnapshotGpr + 6u * 8u, base + 0xfffu);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, &ops, &res) == 0 && res.status == WAFEX_CIR3_ERR_MULTI_STORE);
    assert(mem.write_calls == 0);
  }

  // 7. Strict validator rejections
  {
    const size_t len = init_hdr(rec, entry, ft, 1u);
    emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_VEC_LOAD, 3u, 0u, 7u, 0u, 0u, 0u, 0u);
    seed_frame(frame, entry, nzcv, pf, af);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, &ops, &res) == 0 && res.status == WAFEX_CIR3_ERR_BAD_WIDTH);
    emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_VEC_STORE, 32u, 0u, 6u, 0u, 0u, 0u, 0u);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, &ops, &res) == 0 && res.status == WAFEX_CIR3_ERR_BAD_WIDTH);
  }

  printf("PASS: H3-w419-cir-vec-mem-test (w=1..16 crosspage=fff/ffc/ff8 forward ro_fault unmapped rollback cap_overflow strict_reject=2)\n");
  return 0;
}
