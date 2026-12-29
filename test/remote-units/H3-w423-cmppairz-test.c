// SPDX-License-Identifier: MIT
// H3 W423 unit test:
//   1) OP_CMPPAIRZ zero-opcode composition (Xor/Xor/Or/Clz/RmifNzcv) at 32-bit and 64-bit widths:
//      match (ZF=1), lo-only/hi-only/both mismatch (ZF=0), upper-32 garbage ignored on w=4,
//      constant-folded RmifNzcv imm=4/0, all 8 initial (N,C,V) states + PF/AF preserved.
//   2) Chained OP_CASPAIR (op76) + OP_CMPPAIRZ (exact lock cmpxchg8b/16b ZF contract).
//   3) Intel silicon-verified PABSB/W/D (op70 fm=14), PMULLD/W (op70 fm=19), PUNPCKLBW (op51).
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

static void seed_frame(uint8_t *f, uint64_t rip, uint8_t nzcv_b3, uint32_t pf, uint32_t af) {
  memset(f, 0, SnapshotFrameSize);
  wr64(f + SnapshotRip, rip);
  f[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = nzcv_b3;
  wr32(f + SnapshotParity, pf);
  wr32(f + SnapshotAux, af);
}

static void emit_cmppairz(uint8_t *rec, uint32_t base, uint8_t w,
                          uint8_t s1l, uint8_t s1h, uint8_t s2l, uint8_t s2h) {
  const uint8_t rot = (w == 4u) ? 3u : 4u;
  emit_rec3(rec, base + 0u, (uint8_t)WAFEX_CIR3_OP_XOR, w, 62u, s1l, s2l, 0u, 0u, 0ULL);
  emit_rec3(rec, base + 1u, (uint8_t)WAFEX_CIR3_OP_XOR, w, 63u, s1h, s2h, 0u, 0u, 0ULL);
  emit_rec3(rec, base + 2u, (uint8_t)WAFEX_CIR3_OP_OR,  w, 62u, 62u, 63u, 0u, 0u, 0ULL);
  emit_rec3(rec, base + 3u, (uint8_t)WAFEX_CIR3_OP_CLZ, w, 62u, 62u, 0u,  0u, 0u, 0ULL);
  emit_rec3(rec, base + 4u, (uint8_t)WAFEX_CIR3_OP_RMIF_NZCV, 8u, 0u, 62u, rot, 0x40u, 0u, 0ULL);
}

typedef struct TestMem {
  uint64_t base;
  uint8_t data[128];
} TestMem;

static int mem_read(void *ctx, uint64_t ea, uint8_t w, uint64_t *out) {
  TestMem *m = (TestMem *)ctx;
  if (ea < m->base || ea + w > m->base + sizeof(m->data)) return -1;
  uint64_t v = 0u;
  for (uint8_t i = 0u; i < w; ++i) v |= ((uint64_t)m->data[(ea - m->base) + i]) << (i * 8u);
  *out = v;
  return 0;
}
static int mem_probe(void *ctx, uint64_t ea, uint8_t w) {
  TestMem *m = (TestMem *)ctx;
  return (ea >= m->base && ea + w <= m->base + sizeof(m->data)) ? 0 : -1;
}
static int mem_write(void *ctx, uint64_t ea, uint8_t w, uint64_t val) {
  TestMem *m = (TestMem *)ctx;
  if (ea < m->base || ea + w > m->base + sizeof(m->data)) return -1;
  for (uint8_t i = 0u; i < w; ++i) m->data[(ea - m->base) + i] = (uint8_t)((val >> (i * 8u)) & 0xffULL);
  return 0;
}

int main(void) {
  const uint64_t entry = 0x400000ULL, ft = 0x400010ULL;
  uint8_t rec[1024];
  uint8_t frame[SnapshotFrameSize];
  WafexColdIR2BResult res;

  // 1) Exhaustive N/C/V/PF/AF preservation + match/mismatch at w=4 and w=8.
  const uint8_t ncv_cases[] = {0x00u, 0x10u, 0x20u, 0x30u, 0x80u, 0x90u, 0xa0u, 0xb0u};
  const uint32_t pf_cases[2] = {0u, 0x55u};
  const uint32_t af_cases[2] = {0u, 0x10u};
  const struct { uint64_t a0, a1, b0, b1; uint8_t z4, z8; } pairs[] = {
    {0x11223344ULL, 0x55667788ULL, 0x11223344ULL, 0x55667788ULL, 1u, 1u}, // exact match
    {0xdeadbeef11223344ULL, 0xcafebabe55667788ULL, 0x11223344ULL, 0x55667788ULL, 1u, 0u}, // w4 ignores high32
    {0x11223345ULL, 0x55667788ULL, 0x11223344ULL, 0x55667788ULL, 0u, 0u}, // lo mismatch
    {0x11223344ULL, 0x55667789ULL, 0x11223344ULL, 0x55667788ULL, 0u, 0u}, // hi mismatch
    {0x0ULL, 0x0ULL, 0xffffffffffffffffULL, 0xffffffffffffffffULL, 0u, 0u}, // all-bits mismatch
    {0xffffffffffffffffULL, 0xffffffffffffffffULL, 0xffffffffffffffffULL, 0xffffffffffffffffULL, 1u, 1u}, // all-ones match
  };
  size_t checks = 0u;
  for (size_t pi = 0u; pi < sizeof(pairs) / sizeof(pairs[0]); ++pi) {
    for (size_t ni = 0u; ni < sizeof(ncv_cases); ++ni) {
      for (size_t f = 0u; f < 2u; ++f) {
        const uint8_t init_z = (uint8_t)((f == 0u) ? 0x00u : 0x40u);
        const uint8_t nzcv_in = (uint8_t)(ncv_cases[ni] | init_z);
        const uint32_t pf = pf_cases[f], af = af_cases[f];
        for (int wi = 0; wi < 2; ++wi) {
          const uint8_t w = (wi == 0) ? 4u : 8u;
          const uint8_t exp_z = (wi == 0) ? pairs[pi].z4 : pairs[pi].z8;
          const size_t len = init_hdr3(rec, entry, ft, 5u);
          emit_cmppairz(rec, 0u, w, 0u, 2u, 1u, 3u);
          seed_frame(frame, entry, nzcv_in, pf, af);
          wr64(frame + SnapshotGpr + 0u * 8u, pairs[pi].a0);
          wr64(frame + SnapshotGpr + 2u * 8u, pairs[pi].a1);
          wr64(frame + SnapshotGpr + 1u * 8u, pairs[pi].b0);
          wr64(frame + SnapshotGpr + 3u * 8u, pairs[pi].b1);
          assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
          const uint8_t exp_nzcv = (uint8_t)((nzcv_in & 0xbfu) | (exp_z ? 0x40u : 0x00u));
          assert(frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] == exp_nzcv);
          assert(rd32(frame + SnapshotParity) == pf);
          assert(rd32(frame + SnapshotAux) == af);
          ++checks;
        }
      }
    }
  }

  // 2) Constant-folded CmpPairZ (RmifNzcv imm=4 / imm=0, fm=0x41).
  for (uint8_t z = 0u; z <= 1u; ++z) {
    const size_t len = init_hdr3(rec, entry, ft, 1u);
    emit_rec3(rec, 0u, (uint8_t)WAFEX_CIR3_OP_RMIF_NZCV, 8u, 0u, 0u, 0u, 0x41u, 0u, z ? 4ULL : 0ULL);
    const uint8_t nzcv_in = (uint8_t)(0xb0u | (z ? 0x00u : 0x40u));
    seed_frame(frame, entry, nzcv_in, 0x55u, 0x10u);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert(frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] == (uint8_t)(0xb0u | (z ? 0x40u : 0x00u)));
    assert(rd32(frame + SnapshotParity) == 0x55u && rd32(frame + SnapshotAux) == 0x10u);
  }

  // 3) Chained OP_CASPAIR (op76) + OP_CMPPAIRZ (exact lock cmpxchg16b semantics).
  TestMem mem;
  memset(&mem, 0, sizeof(mem));
  mem.base = 0x500000ULL;
  WafexColdIRMemOps ops = {&mem, mem_read, mem_probe, mem_write};
  {
    const size_t len = init_hdr3(rec, entry, ft, 7u);
    // Stage desired (rbx=3, rcx=1), exec CASPair (out=r8(8),r9(9), addr=rdi(7), exp=rax(0),rdx(2)), then CmpPairZ(r8,r9,rax,rdx)
    emit_rec3(rec, 0u, (uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 8u, 0u, 3u, 1u, 0u, 0u, 0ULL);
    emit_rec3(rec, 1u, (uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 8u, 8u, 7u, 9u, 1u, (uint16_t)((0u << 8) | 2u), 0ULL);
    emit_cmppairz(rec, 2u, 8u, 8u, 9u, 0u, 2u);
    wr64(mem.data + 0x10u, 0xaaaaULL); wr64(mem.data + 0x18u, 0xbbbbULL);
    // Match -> writes & ZF=1, N/C/V/PF/AF preserved
    seed_frame(frame, entry, 0x90u, 0x55u, 0x10u);
    wr64(frame + SnapshotGpr + 7u * 8u, mem.base + 0x10u);
    wr64(frame + SnapshotGpr + 0u * 8u, 0xaaaaULL); wr64(frame + SnapshotGpr + 2u * 8u, 0xbbbbULL);
    wr64(frame + SnapshotGpr + 3u * 8u, 0xccccULL); wr64(frame + SnapshotGpr + 1u * 8u, 0xddddULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, &ops, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert(rd64(mem.data + 0x10u) == 0xccccULL && rd64(mem.data + 0x18u) == 0xddddULL);
    assert(frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] == 0xd0u);
    assert(rd32(frame + SnapshotParity) == 0x55u && rd32(frame + SnapshotAux) == 0x10u);
    // Mismatch -> no write & ZF=0, N/C/V/PF/AF preserved
    seed_frame(frame, entry, 0xd0u, 0x55u, 0x10u);
    wr64(frame + SnapshotGpr + 7u * 8u, mem.base + 0x10u);
    wr64(frame + SnapshotGpr + 0u * 8u, 0xaaaaULL); wr64(frame + SnapshotGpr + 2u * 8u, 0xbbbbULL);
    wr64(frame + SnapshotGpr + 3u * 8u, 0x1111ULL); wr64(frame + SnapshotGpr + 1u * 8u, 0x2222ULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, &ops, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert(rd64(mem.data + 0x10u) == 0xccccULL && rd64(mem.data + 0x18u) == 0xddddULL);
    assert(frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] == 0x90u);
    assert(rd32(frame + SnapshotParity) == 0x55u && rd32(frame + SnapshotAux) == 0x10u);
  }

  // 4) Intel silicon-verified SSSE3/SSE4.1/SSE2 (PABSB/W/D, PMULLD/W, PUNPCKLBW).
  const uint64_t va[2] = {0x8001ff7f80000001ULL, 0x123456789abcdef0ULL};
  const uint64_t vb[2] = {0x0102030480007fffULL, 0xfedcba9876543210ULL};
  const struct { uint8_t op, w, src, src2, fm; uint64_t lo, hi; } vec[] = {
    {(uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, 1u, 1u, 0u, 14u, 0x0102030480007f01ULL, 0x0224466876543210ULL}, // PABSB
    {(uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, 2u, 1u, 0u, 14u, 0x0102030480007fffULL, 0x0124456876543210ULL}, // PABSW
    {(uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, 4u, 1u, 0u, 14u, 0x010203047fff8001ULL, 0x0123456876543210ULL}, // PABSD
    {(uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, 4u, 0u, 1u, 19u, 0x84047afc00007fffULL, 0x350687405618cf00ULL}, // PMULLD
    {(uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, 2u, 0u, 1u, 19u, 0x01027afc00007fffULL, 0x3cb087406db0cf00ULL}, // PMULLW
    {(uint8_t)WAFEX_CIR3_OP_VEC_ZIP_LO,  1u, 0u, 1u, 0u,  0x808000007f00ff01ULL, 0x0180020103ff047fULL}, // PUNPCKLBW
  };
  for (size_t i = 0u; i < sizeof(vec) / sizeof(vec[0]); ++i) {
    const size_t len = init_hdr3(rec, entry, ft, 1u);
    emit_rec3(rec, 0u, vec[i].op, vec[i].w, 0u, vec[i].src, vec[i].src2, vec[i].fm, 0u, 0ULL);
    seed_frame(frame, entry, 0xb0u, 0x55u, 0x10u);
    memcpy(frame + SnapshotXmm, va, 16u);
    memcpy(frame + SnapshotXmm + 16u, vb, 16u);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert(rd64(frame + SnapshotXmm) == vec[i].lo && rd64(frame + SnapshotXmm + 8u) == vec[i].hi);
    assert(frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] == 0xb0u);
    assert(rd32(frame + SnapshotParity) == 0x55u && rd32(frame + SnapshotAux) == 0x10u);
  }

  printf("PASS: H3-w423-cmppairz-test (cmppairz_cases=%zu caspair_chain=2 ssse3_sse41_silicon=6)\n", checks);
  return 0;
}
