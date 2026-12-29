// SPDX-License-Identifier: MIT
// H3 W421 unit test: OP_RBIT (op75 fm=1) and OP_CASPAIR (op76 fm=0/1).
// Covers 32/64-bit RBIT, 32/64-bit CASPair match/mismatch/unconditional-RO-fault/
// mid-write-rollback/store-forwarding/aliasing/unarmed-reject/width-mismatch/cap-overflow,
// zero-flag-clobber, and strict validator rejects.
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
  uint8_t data[256];
  int fail_write_on_call;
  int write_calls;
  int probe_calls;
  int probe_fail_on_call;
} TestMem;

static int mem_read(void *ctx, uint64_t ea, uint8_t w, uint64_t *out) {
  TestMem *m = (TestMem *)ctx;
  if (ea < m->base || ea + w > m->base + sizeof(m->data)) return -1;
  uint64_t v = 0u;
  for (uint8_t i = 0u; i < w; ++i) {
    v |= ((uint64_t)m->data[(ea - m->base) + i]) << (i * 8u);
  }
  *out = v;
  return 0;
}

static int mem_probe_write(void *ctx, uint64_t ea, uint8_t w) {
  TestMem *m = (TestMem *)ctx;
  m->probe_calls += 1;
  if (m->probe_fail_on_call > 0 && m->probe_calls == m->probe_fail_on_call) return -1;
  if (ea < m->base || ea + w > m->base + sizeof(m->data)) return -1;
  return 0;
}

static int mem_write(void *ctx, uint64_t ea, uint8_t w, uint64_t val) {
  TestMem *m = (TestMem *)ctx;
  m->write_calls += 1;
  if (m->fail_write_on_call > 0 && m->write_calls == m->fail_write_on_call) return -1;
  if (ea < m->base || ea + w > m->base + sizeof(m->data)) return -1;
  for (uint8_t i = 0u; i < w; ++i) {
    m->data[(ea - m->base) + i] = (uint8_t)((val >> (i * 8u)) & 0xffULL);
  }
  return 0;
}

static uint64_t ref_bitrev(uint64_t v, uint32_t bits) {
  uint64_t r = 0u;
  for (uint32_t i = 0u; i < bits; ++i) {
    r = (r << 1u) | ((v >> i) & 1ULL);
  }
  return r;
}

int main(void) {
  const uint64_t entry = 0x400000ULL;
  const uint64_t ft = 0x400010ULL;
  const uint8_t nzcv = 0xb0u;
  const uint32_t pf = 0x55u;
  const uint32_t af = 0x10u;
  uint8_t rec[WAFEX_CIR3_HEADER_BYTES + 20u * WAFEX_CIR3_RECORD_BYTES];
  uint8_t frame[SnapshotFrameSize];
  WafexColdIR2BResult res;

  // 1) OP_RBIT (op75 fm=1) w=4 and w=8, zero flags.
  const uint64_t vals32[] = {0x0ULL, 0x1ULL, 0x80000000ULL, 0x12345678ULL, 0xffffffffULL, 0xdeadbeefcafebabeULL};
  for (size_t i = 0u; i < sizeof(vals32) / sizeof(vals32[0]); ++i) {
    const size_t len = init_hdr(rec, entry, ft, 1u);
    emit_rec(rec, 0u, (uint8_t)WAFEX_CIR3_OP_CRC32, 4u, 0u, 1u, 0u, 1u, 0u, 0ULL);
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 1u * 8u, vals32[i]);
    wr64(frame + SnapshotGpr + 0u * 8u, 0xaaaaaaaaaaaaaaaaULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert(rd64(frame + SnapshotGpr + 0u * 8u) == ref_bitrev(vals32[i], 32u));
    assert_flags_kept(frame, nzcv, pf, af);
  }
  const uint64_t vals64[] = {0x0ULL, 0x1ULL, 0x8000000000000000ULL, 0x0123456789abcdefULL, 0xffffffffffffffffULL};
  for (size_t i = 0u; i < sizeof(vals64) / sizeof(vals64[0]); ++i) {
    const size_t len = init_hdr(rec, entry, ft, 1u);
    emit_rec(rec, 0u, (uint8_t)WAFEX_CIR3_OP_CRC32, 8u, 2u, 3u, 0u, 1u, 0u, 0ULL);
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 3u * 8u, vals64[i]);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert(rd64(frame + SnapshotGpr + 2u * 8u) == ref_bitrev(vals64[i], 64u));
    assert_flags_kept(frame, nzcv, pf, af);
  }

  // 2) OP_CAS_PAIR (op76) w=4 (cmpxchg8b) & w=8 (cmpxchg16b).
  TestMem mem;
  memset(&mem, 0, sizeof(mem));
  mem.base = 0x500000ULL;
  WafexColdIRMemOps ops = {&mem, mem_read, mem_probe_write, mem_write};

  // w=8 match (addr=7, des_lo=1, des_hi=3, exp_lo=0, exp_hi=2, out_lo=0, out_hi=2)
  {
    memset(mem.data, 0, sizeof(mem.data));
    mem.fail_write_on_call = 0; mem.write_calls = 0; mem.probe_calls = 0; mem.probe_fail_on_call = 0;
    wr64(mem.data + 0x10u, 0x1111222233334444ULL);
    wr64(mem.data + 0x18u, 0x5555666677778888ULL);
    const size_t len = init_hdr(rec, entry, ft, 2u);
    emit_rec(rec, 0u, (uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 8u, 0u, 1u, 3u, 0u, 0u, 0ULL);
    emit_rec(rec, 1u, (uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 8u, 0u, 7u, 2u, 1u, (uint16_t)((0u << 8) | 2u), 0ULL);
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 7u * 8u, mem.base + 0x10u);
    wr64(frame + SnapshotGpr + 0u * 8u, 0x1111222233334444ULL);
    wr64(frame + SnapshotGpr + 2u * 8u, 0x5555666677778888ULL);
    wr64(frame + SnapshotGpr + 1u * 8u, 0xaaaabbbbccccddddULL);
    wr64(frame + SnapshotGpr + 3u * 8u, 0xeeeeffff00001111ULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, &ops, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert(rd64(mem.data + 0x10u) == 0xaaaabbbbccccddddULL);
    assert(rd64(mem.data + 0x18u) == 0xeeeeffff00001111ULL);
    assert(rd64(frame + SnapshotGpr + 0u * 8u) == 0x1111222233334444ULL);
    assert(rd64(frame + SnapshotGpr + 2u * 8u) == 0x5555666677778888ULL);
    assert(mem.probe_calls == 2 && mem.write_calls == 2);
    assert_flags_kept(frame, nzcv, pf, af);
  }

  // w=8 mismatch: no writes, returns old pair, still probes BOTH halves.
  {
    memset(mem.data, 0, sizeof(mem.data));
    mem.fail_write_on_call = 0; mem.write_calls = 0; mem.probe_calls = 0; mem.probe_fail_on_call = 0;
    wr64(mem.data + 0x10u, 0x1111222233334444ULL);
    wr64(mem.data + 0x18u, 0x9999999999999999ULL);
    const size_t len = init_hdr(rec, entry, ft, 2u);
    emit_rec(rec, 0u, (uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 8u, 0u, 1u, 3u, 0u, 0u, 0ULL);
    emit_rec(rec, 1u, (uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 8u, 0u, 7u, 2u, 1u, (uint16_t)((0u << 8) | 2u), 0ULL);
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 7u * 8u, mem.base + 0x10u);
    wr64(frame + SnapshotGpr + 0u * 8u, 0x1111222233334444ULL);
    wr64(frame + SnapshotGpr + 2u * 8u, 0x5555666677778888ULL);
    wr64(frame + SnapshotGpr + 1u * 8u, 0xaaaabbbbccccddddULL);
    wr64(frame + SnapshotGpr + 3u * 8u, 0xeeeeffff00001111ULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, &ops, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert(rd64(mem.data + 0x10u) == 0x1111222233334444ULL);
    assert(rd64(mem.data + 0x18u) == 0x9999999999999999ULL);
    assert(rd64(frame + SnapshotGpr + 0u * 8u) == 0x1111222233334444ULL);
    assert(rd64(frame + SnapshotGpr + 2u * 8u) == 0x9999999999999999ULL);
    assert(mem.probe_calls == 2 && mem.write_calls == 0);
    assert_flags_kept(frame, nzcv, pf, af);
  }

  // w=8 mismatch on RO page (2nd half probe fault): must fault unconditionally.
  {
    mem.fail_write_on_call = 0; mem.write_calls = 0; mem.probe_calls = 0; mem.probe_fail_on_call = 2;
    const size_t len = init_hdr(rec, entry, ft, 2u);
    emit_rec(rec, 0u, (uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 8u, 0u, 1u, 3u, 0u, 0u, 0ULL);
    emit_rec(rec, 1u, (uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 8u, 0u, 7u, 2u, 1u, (uint16_t)((0u << 8) | 2u), 0ULL);
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 7u * 8u, mem.base + 0x10u);
    wr64(frame + SnapshotGpr + 0u * 8u, 0xdeadbeefULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, &ops, &res) == 0 &&
           res.status == WAFEX_CIR3_ERR_MEM_PROBE_FAULT);
    assert(mem.probe_calls == 2 && mem.write_calls == 0);
    assert(rd64(frame + SnapshotGpr + 0u * 8u) == 0xdeadbeefULL);
  }

  // w=8 match mid-write failure (2nd write fails): rolls back 1st half and preserves frame.
  {
    memset(mem.data, 0, sizeof(mem.data));
    mem.fail_write_on_call = 2; mem.write_calls = 0; mem.probe_calls = 0; mem.probe_fail_on_call = 0;
    wr64(mem.data + 0x20u, 0x123456789abcdef0ULL);
    wr64(mem.data + 0x28u, 0xfedcba9876543210ULL);
    const size_t len = init_hdr(rec, entry, ft, 2u);
    emit_rec(rec, 0u, (uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 8u, 0u, 1u, 3u, 0u, 0u, 0ULL);
    emit_rec(rec, 1u, (uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 8u, 0u, 7u, 2u, 1u, (uint16_t)((0u << 8) | 2u), 0ULL);
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 7u * 8u, mem.base + 0x20u);
    wr64(frame + SnapshotGpr + 0u * 8u, 0x123456789abcdef0ULL);
    wr64(frame + SnapshotGpr + 2u * 8u, 0xfedcba9876543210ULL);
    wr64(frame + SnapshotGpr + 1u * 8u, 0x1111111111111111ULL);
    wr64(frame + SnapshotGpr + 3u * 8u, 0x2222222222222222ULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, &ops, &res) == 0 &&
           res.status != WAFEX_CIR3_OK);
    assert(rd64(mem.data + 0x20u) == 0x123456789abcdef0ULL);
    assert(rd64(mem.data + 0x28u) == 0xfedcba9876543210ULL);
    assert(rd64(frame + SnapshotGpr + 1u * 8u) == 0x1111111111111111ULL);
  }

  // w=4 match (cmpxchg8b): high 32 bits ignored on inputs and zero-extended on outputs.
  {
    memset(mem.data, 0, sizeof(mem.data));
    mem.fail_write_on_call = 0; mem.write_calls = 0; mem.probe_calls = 0; mem.probe_fail_on_call = 0;
    wr32(mem.data + 0x30u, 0x11223344u);
    wr32(mem.data + 0x34u, 0x55667788u);
    const size_t len = init_hdr(rec, entry, ft, 2u);
    emit_rec(rec, 0u, (uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 4u, 0u, 1u, 3u, 0u, 0u, 0ULL);
    emit_rec(rec, 1u, (uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 4u, 0u, 7u, 2u, 1u, (uint16_t)((0u << 8) | 2u), 0ULL);
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 7u * 8u, mem.base + 0x30u);
    wr64(frame + SnapshotGpr + 0u * 8u, 0xdeadbeef11223344ULL);
    wr64(frame + SnapshotGpr + 2u * 8u, 0xcafebabe55667788ULL);
    wr64(frame + SnapshotGpr + 1u * 8u, 0xffffffff99aabbccULL);
    wr64(frame + SnapshotGpr + 3u * 8u, 0xffffffffddeeff00ULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, &ops, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert(rd32(mem.data + 0x30u) == 0x99aabbccu);
    assert(rd32(mem.data + 0x34u) == 0xddeeff00u);
    assert(rd64(frame + SnapshotGpr + 0u * 8u) == 0x11223344ULL);
    assert(rd64(frame + SnapshotGpr + 2u * 8u) == 0x55667788ULL);
    assert_flags_kept(frame, nzcv, pf, af);
  }

  // Store-forwarding into CASPair: prior 64-bit store to ea is visible to CASPair.
  {
    memset(mem.data, 0, sizeof(mem.data));
    mem.fail_write_on_call = 0; mem.write_calls = 0; mem.probe_calls = 0; mem.probe_fail_on_call = 0;
    const size_t len = init_hdr(rec, entry, ft, 3u);
    emit_rec(rec, 0u, (uint8_t)WAFEX_CIR3_OP_STORE, 8u, 0u, 7u, 8u, 0u, 0u, 0ULL);
    emit_rec(rec, 1u, (uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 8u, 0u, 1u, 3u, 0u, 0u, 0ULL);
    emit_rec(rec, 2u, (uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 8u, 0u, 7u, 2u, 1u, (uint16_t)((0u << 8) | 2u), 0ULL);
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 7u * 8u, mem.base + 0x40u);
    wr64(frame + SnapshotGpr + 8u * 8u, 0x0102030405060708ULL);
    wr64(frame + SnapshotGpr + 0u * 8u, 0x0102030405060708ULL);
    wr64(frame + SnapshotGpr + 2u * 8u, 0x0ULL);
    wr64(frame + SnapshotGpr + 1u * 8u, 0x1111222233334444ULL);
    wr64(frame + SnapshotGpr + 3u * 8u, 0x5555666677778888ULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, &ops, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert(rd64(mem.data + 0x40u) == 0x1111222233334444ULL);
    assert(rd64(mem.data + 0x48u) == 0x5555666677778888ULL);
  }

  // Aliasing: out_lo/out_hi overlap des_lo/des_hi (1,3).
  {
    memset(mem.data, 0, sizeof(mem.data));
    mem.fail_write_on_call = 0; mem.write_calls = 0; mem.probe_calls = 0; mem.probe_fail_on_call = 0;
    wr64(mem.data + 0x50u, 0xaaaaULL);
    wr64(mem.data + 0x58u, 0xbbbbULL);
    const size_t len = init_hdr(rec, entry, ft, 2u);
    emit_rec(rec, 0u, (uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 8u, 0u, 1u, 3u, 0u, 0u, 0ULL);
    emit_rec(rec, 1u, (uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 8u, 1u, 7u, 3u, 1u, (uint16_t)((0u << 8) | 2u), 0ULL);
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 7u * 8u, mem.base + 0x50u);
    wr64(frame + SnapshotGpr + 0u * 8u, 0xaaaaULL);
    wr64(frame + SnapshotGpr + 2u * 8u, 0xbbbbULL);
    wr64(frame + SnapshotGpr + 1u * 8u, 0xccccULL);
    wr64(frame + SnapshotGpr + 3u * 8u, 0xddddULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, &ops, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert(rd64(mem.data + 0x50u) == 0xccccULL && rd64(mem.data + 0x58u) == 0xddddULL);
    assert(rd64(frame + SnapshotGpr + 1u * 8u) == 0xaaaaULL && rd64(frame + SnapshotGpr + 3u * 8u) == 0xbbbbULL);
  }

  // Unarmed fm=1 rejected; mismatched fm=0/fm=1 width rejected; store cap overflow rejected.
  {
    mem.fail_write_on_call = 0; mem.probe_fail_on_call = 0;
    const size_t len1 = init_hdr(rec, entry, ft, 1u);
    emit_rec(rec, 0u, (uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 8u, 0u, 7u, 2u, 1u, (uint16_t)((0u << 8) | 2u), 0ULL);
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 7u * 8u, mem.base + 0x10u);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len1, 16u, &ops, &res) == 0 &&
           res.status == WAFEX_CIR3_ERR_BAD_OPERAND);

    const size_t len2 = init_hdr(rec, entry, ft, 2u);
    emit_rec(rec, 0u, (uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 4u, 0u, 1u, 3u, 0u, 0u, 0ULL);
    emit_rec(rec, 1u, (uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 8u, 0u, 7u, 2u, 1u, (uint16_t)((0u << 8) | 2u), 0ULL);
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 7u * 8u, mem.base + 0x10u);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len2, 16u, &ops, &res) == 0 &&
           res.status == WAFEX_CIR3_ERR_BAD_OPERAND);

    const size_t len3 = init_hdr(rec, entry, ft, 17u);
    for (uint32_t i = 0u; i < 15u; ++i) {
      emit_rec(rec, i, (uint8_t)WAFEX_CIR3_OP_STORE, 4u, 0u, 7u, 8u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, (uint64_t)(i * 4u));
    }
    emit_rec(rec, 15u, (uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 8u, 0u, 1u, 3u, 0u, 0u, 0ULL);
    emit_rec(rec, 16u, (uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 8u, 0u, 7u, 2u, 1u, (uint16_t)((0u << 8) | 2u), 0ULL);
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 7u * 8u, mem.base + 0x80u);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len3, 32u, &ops, &res) == 0 &&
           res.status == WAFEX_CIR3_ERR_MULTI_STORE);
  }

  // 3) Strict validator rejects.
  const struct {
    uint8_t op, w, dst, src, src2, fm;
    uint16_t rsv;
    uint64_t imm;
    uint32_t err;
  } neg[] = {
    {(uint8_t)WAFEX_CIR3_OP_CRC32,    2u, 0u, 1u, 0u, 1u, 0u, 0ULL, (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH},
    {(uint8_t)WAFEX_CIR3_OP_CRC32,    4u, 0u, 1u, 2u, 1u, 0u, 0ULL, (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND},
    {(uint8_t)WAFEX_CIR3_OP_CRC32,    4u, 0u, 1u, 0u, 1u, 0u, 1ULL, (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND},
    {(uint8_t)WAFEX_CIR3_OP_CRC32,    4u, 0u, 1u, 0u, 2u, 0u, 0ULL, (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE},
    {(uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 2u, 0u, 1u, 3u, 0u, 0u, 0ULL, (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH},
    {(uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 8u, 0u, 1u, 3u, 2u, 0u, 0ULL, (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE},
    {(uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 8u, 1u, 1u, 3u, 0u, 0u, 0ULL, (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND},
    {(uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 8u, 0u, 1u, 3u, 0u, 1u, 0ULL, (uint32_t)WAFEX_CIR3_ERR_BAD_RESERVED},
    {(uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 8u, 2u, 7u, 2u, 1u, 0u, 0ULL, (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND},
    {(uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 8u, 0u, 7u, 2u, 1u, 0x4000u, 0ULL, (uint32_t)WAFEX_CIR3_ERR_BAD_RESERVED},
    {(uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 8u, 0u, 7u, 2u, 1u, 0x0040u, 0ULL, (uint32_t)WAFEX_CIR3_ERR_BAD_RESERVED},
    {(uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 8u, 0u, 7u, 2u, 1u, 0u, 1ULL, (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND},
  };
  for (size_t i = 0u; i < sizeof(neg) / sizeof(neg[0]); ++i) {
    const size_t len = init_hdr(rec, entry, ft, 1u);
    emit_rec(rec, 0u, neg[i].op, neg[i].w, neg[i].dst, neg[i].src, neg[i].src2, neg[i].fm, neg[i].rsv, neg[i].imm);
    seed_frame(frame, entry, nzcv, pf, af);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, &ops, &res) == 0 && res.status == neg[i].err);
  }

  printf("PASS: H3-w421-cir-nt-caspair-int-test (op75 fm=1 rbit32/64 op76 caspair32/64 strict_reject=%zu)\n",
         sizeof(neg) / sizeof(neg[0]));
  return 0;
}
