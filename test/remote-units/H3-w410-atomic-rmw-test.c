// SPDX-License-Identifier: MIT
// H3 W410: executable tests for WAFEX_CIR3_OP_ATOMIC_RMW (68u) and
// WAFEX_CIR3_OP_CAS (69u) matching AtomicOps.cpp & GuestMemoryOps.cpp:1210-1400
// across w=1|2|4|8, reg/imm modes, aliasing, shadow forwarding, RO-page fault
// on CAS mismatch, multi-write undo rollback, MAX_STORES cap, and strict
// validator rejections.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ColdIR2BExecute.h"
#include "SnapshotFrame.h"

#define PAGE_BASE 0x500000ULL
#define PAGE_SIZE 4096u

enum AtomicKind {
  AK_SWAP = 0u,
  AK_ADD  = 1u,
  AK_SUB  = 2u,
  AK_AND  = 3u,
  AK_OR   = 4u,
  AK_XOR  = 5u,
  AK_CLR  = 6u,
  AK_NEG  = 7u,
};

typedef struct TestMem {
  uint8_t page[PAGE_SIZE];
  uint8_t page2[PAGE_SIZE];
  uint64_t base1;
  uint64_t base2;
  int read_only;
  int fail_read;
  int fail_write_at;
  int probe_calls;
  int write_calls;
  int read_calls;
} TestMem;

static void wr16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void wr32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void wr64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static uint64_t wmask(uint8_t w) {
  return (w == 1u) ? 0xffULL : (w == 2u) ? 0xffffULL : (w == 4u) ? 0xffffffffULL : ~0ULL;
}

static int mem_read(void *ctx, uint64_t addr, uint8_t w, uint64_t *out) {
  TestMem *m = (TestMem *)ctx;
  m->read_calls++;
  if (m->fail_read) return -1;
  uint64_t v = 0;
  if (addr >= m->base1 && addr <= m->base1 + PAGE_SIZE - w) {
    memcpy(&v, m->page + (addr - m->base1), w);
    *out = v & wmask(w);
    return 0;
  }
  if (addr >= m->base2 && addr <= m->base2 + PAGE_SIZE - w) {
    memcpy(&v, m->page2 + (addr - m->base2), w);
    *out = v & wmask(w);
    return 0;
  }
  return -1;
}

static int mem_probe_write(void *ctx, uint64_t addr, uint8_t w) {
  TestMem *m = (TestMem *)ctx;
  m->probe_calls++;
  if (m->read_only) return -1;
  if (addr >= m->base1 && addr <= m->base1 + PAGE_SIZE - w) return 0;
  if (addr >= m->base2 && addr <= m->base2 + PAGE_SIZE - w) return 0;
  return -1;
}

static int mem_write(void *ctx, uint64_t addr, uint8_t w, uint64_t val) {
  TestMem *m = (TestMem *)ctx;
  m->write_calls++;
  if (m->fail_write_at > 0 && m->write_calls == m->fail_write_at) return -1;
  uint64_t masked = val & wmask(w);
  if (addr >= m->base1 && addr <= m->base1 + PAGE_SIZE - w) {
    memcpy(m->page + (addr - m->base1), &masked, w);
    return 0;
  }
  if (addr >= m->base2 && addr <= m->base2 + PAGE_SIZE - w) {
    memcpy(m->page2 + (addr - m->base2), &masked, w);
    return 0;
  }
  return -1;
}

static void init_mem(TestMem *m) {
  memset(m, 0, sizeof(*m));
  m->base1 = PAGE_BASE;
  m->base2 = PAGE_BASE + 0x10000ULL;
}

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

static void seed_frame(uint8_t *f, uint64_t rip, uint64_t r0, uint64_t r1,
                       uint64_t r2, uint64_t r3, uint8_t nzcv_b3, uint32_t pf, uint32_t af) {
  memset(f, 0, SnapshotFrameSize);
  wr64(f + SnapshotRip, rip);
  wr64(f + SnapshotGpr + 0u * 8u, r0);
  wr64(f + SnapshotGpr + 1u * 8u, r1);
  wr64(f + SnapshotGpr + 2u * 8u, r2);
  wr64(f + SnapshotGpr + 3u * 8u, r3);
  f[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = nzcv_b3;
  wr32(f + SnapshotParity, pf);
  wr32(f + SnapshotAux, af);
}

static uint64_t expected_rmw(uint8_t kind, uint64_t oldv, uint64_t val, uint64_t mask) {
  switch (kind) {
    case AK_SWAP: return val & mask;
    case AK_ADD:  return (oldv + val) & mask;
    case AK_SUB:  return (oldv - val) & mask;
    case AK_AND:  return (oldv & val) & mask;
    case AK_OR:   return (oldv | val) & mask;
    case AK_XOR:  return (oldv ^ val) & mask;
    case AK_CLR:  return (oldv & ~val) & mask;
    case AK_NEG:  return (0ULL - oldv) & mask;
    default: assert(0); return 0;
  }
}

static void test_atomic_rmw_matrix(void) {
  const uint64_t pc = 0x701000ULL;
  const uint8_t widths[4] = {1u, 2u, 4u, 8u};
  const uint8_t nzcv_seed = 0xb0u; /* N=1, Z=0, !C=1 (CF=0), V=1 */
  const uint32_t pf_seed = 0x55u;
  const uint32_t af_seed = 0x10u;

  for (unsigned wi = 0; wi < 4u; ++wi) {
    const uint8_t w = widths[wi];
    const uint64_t m = wmask(w);
    const uint64_t init_mem_v = 0xdeadbeef123456abULL;
    const uint64_t op_val = 0xfedcba9876543219ULL;

    for (unsigned kind = 0; kind < 8u; ++kind) {
      for (unsigned imm_mode = 0; imm_mode < 2u; ++imm_mode) {
        if (kind == AK_NEG && imm_mode) continue;
        TestMem tm;
        init_mem(&tm);
        wr64(tm.page + 16u, init_mem_v);
        WafexColdIRMemOps ops = {&tm, mem_read, mem_probe_write, mem_write};

        uint8_t buf[256];
        const size_t len = init_hdr(buf, pc, pc + 4u, 1u);
        const uint8_t fm = (uint8_t)((kind << 4) | (imm_mode ? WAFEX_CIR3_FM_IMM_MODE : 0u));
        const uint8_t src2 = (imm_mode || kind == AK_NEG) ? 0u : 2u;
        const uint64_t imm = imm_mode ? op_val : 0ULL;
        emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_ATOMIC_RMW, w, 0u, 1u, src2, fm, 0u, imm);

        uint8_t frame[SnapshotFrameSize];
        seed_frame(frame, pc, 0xffffffffffffffffULL, tm.base1 + 16u, op_val, 0ULL, nzcv_seed, pf_seed, af_seed);

        WafexColdIR2BResult res;
        assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 16u, &ops, &res) == 1);
        assert(res.status == WAFEX_CIR3_OK);
        assert(res.committed_store == 1u);
        /* Old value strictly zero-extended */
        assert(rd64(frame + SnapshotGpr + 0u) == (init_mem_v & m));
        /* Memory updated strictly within width bytes */
        uint64_t exp_word = (init_mem_v & ~m) | expected_rmw((uint8_t)kind, init_mem_v & m, op_val & m, m);
        assert(rd64(tm.page + 16u) == exp_word);
        /* Zero flags clobbered */
        assert(frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] == nzcv_seed);
        assert(rd32(frame + SnapshotParity) == pf_seed);
        assert(rd32(frame + SnapshotAux) == af_seed);
      }
    }

    /* Aliasing test: dst == src (base reg overwritten with old value), XCHG */
    {
      TestMem tm;
      init_mem(&tm);
      wr64(tm.page + 32u, init_mem_v);
      WafexColdIRMemOps ops = {&tm, mem_read, mem_probe_write, mem_write};
      uint8_t buf[256];
      const size_t len = init_hdr(buf, pc, pc + 4u, 1u);
      emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_ATOMIC_RMW, w, 1u, 1u, 1u, 0u, 0u, 0u);
      uint8_t frame[SnapshotFrameSize];
      seed_frame(frame, pc, 0ULL, tm.base1 + 32u, 0ULL, 0ULL, nzcv_seed, pf_seed, af_seed);
      WafexColdIR2BResult res;
      assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 16u, &ops, &res) == 1);
      assert(res.status == WAFEX_CIR3_OK && res.committed_store == 1u);
      assert(rd64(frame + SnapshotGpr + 8u) == (init_mem_v & m));
      assert(rd64(tm.page + 32u) == ((init_mem_v & ~m) | ((tm.base1 + 32u) & m)));
    }
  }
}

static void test_cas_and_ro_fault(void) {
  const uint64_t pc = 0x702000ULL;
  const uint8_t widths[4] = {1u, 2u, 4u, 8u};
  const uint8_t nzcv_seed = 0x90u;
  const uint32_t pf_seed = 0x01u;
  const uint32_t af_seed = 0x00u;

  for (unsigned wi = 0; wi < 4u; ++wi) {
    const uint8_t w = widths[wi];
    const uint64_t m = wmask(w);
    const uint64_t orig = 0xaabbccdd11223344ULL;
    const uint64_t desired = 0x5566778899aabbccULL;

    for (unsigned imm_mode = 0; imm_mode < 2u; ++imm_mode) {
      /* Match path: old == expected -> store committed, returns old */
      {
        TestMem tm;
        init_mem(&tm);
        wr64(tm.page + 8u, orig);
        WafexColdIRMemOps ops = {&tm, mem_read, mem_probe_write, mem_write};
        uint8_t buf[256];
        const size_t len = init_hdr(buf, pc, pc + 4u, 1u);
        emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_CAS, w, 0u, 1u,
                 imm_mode ? 0u : 2u,
                 imm_mode ? (uint8_t)WAFEX_CIR3_FM_IMM_MODE : 0u,
                 3u /* expected slot */,
                 imm_mode ? desired : 0ULL);
        uint8_t frame[SnapshotFrameSize];
        seed_frame(frame, pc, ~0ULL, tm.base1 + 8u, desired, (orig & m) | (~m & 0xfeed000000000000ULL),
                   nzcv_seed, pf_seed, af_seed);
        WafexColdIR2BResult res;
        assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 16u, &ops, &res) == 1);
        assert(res.status == WAFEX_CIR3_OK && res.committed_store == 1u);
        assert(rd64(frame + SnapshotGpr + 0u) == (orig & m));
        assert(rd64(tm.page + 8u) == ((orig & ~m) | (desired & m)));
        assert(frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] == nzcv_seed);
        assert(tm.probe_calls == 1 && tm.write_calls == 1);
      }

      /* Mismatch path: old != expected -> NO write, committed_store=0, probe_write STILL called */
      {
        TestMem tm;
        init_mem(&tm);
        wr64(tm.page + 8u, orig);
        WafexColdIRMemOps ops = {&tm, mem_read, mem_probe_write, mem_write};
        uint8_t buf[256];
        const size_t len = init_hdr(buf, pc, pc + 4u, 1u);
        emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_CAS, w, 3u /* alias dst==expected */, 1u,
                 imm_mode ? 0u : 2u,
                 imm_mode ? (uint8_t)WAFEX_CIR3_FM_IMM_MODE : 0u,
                 3u,
                 imm_mode ? desired : 0ULL);
        uint8_t frame[SnapshotFrameSize];
        seed_frame(frame, pc, 0ULL, tm.base1 + 8u, desired, (orig ^ 1ULL) & m,
                   nzcv_seed, pf_seed, af_seed);
        WafexColdIR2BResult res;
        assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 16u, &ops, &res) == 1);
        assert(res.status == WAFEX_CIR3_OK && res.committed_store == 0u);
        assert(rd64(frame + SnapshotGpr + 24u) == (orig & m));
        assert(rd64(tm.page + 8u) == orig);
        assert(tm.probe_calls == 1 && tm.write_calls == 0);
      }
    }
  }

  /* RO-page fault on CAS mismatch (x86 LOCK CMPXCHG always requires write permission) */
  {
    TestMem tm;
    init_mem(&tm);
    tm.read_only = 1;
    wr64(tm.page + 8u, 0x42ULL);
    WafexColdIRMemOps ops = {&tm, mem_read, mem_probe_write, mem_write};
    uint8_t buf[256];
    const size_t len = init_hdr(buf, pc, pc + 4u, 1u);
    emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_CAS, 8u, 0u, 1u, 2u, 0u, 3u, 0ULL);
    uint8_t frame[SnapshotFrameSize];
    uint8_t orig_frame[SnapshotFrameSize];
    seed_frame(frame, pc, 0xdeadULL, tm.base1 + 8u, 0x99ULL, 0x1234ULL /* mismatch */, 0xa0u, 0x33u, 0x10u);
    memcpy(orig_frame, frame, sizeof(frame));
    WafexColdIR2BResult res;
    assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 16u, &ops, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_MEM_PROBE_FAULT && res.committed_store == 0u);
    assert(tm.probe_calls == 1 && tm.write_calls == 0);
    assert(rd64(tm.page + 8u) == 0x42ULL);
    assert(memcmp(frame, orig_frame, sizeof(frame)) == 0);
  }
}

static void test_forwarding_rollback_and_cap(void) {
  const uint64_t pc = 0x703000ULL;

  /* Shadow store-to-load forwarding: Store(ea, 10) -> AtomicAdd(ea, 7) -> Load(ea) == 17 */
  {
    TestMem tm;
    init_mem(&tm);
    wr64(tm.page, 999ULL);
    WafexColdIRMemOps ops = {&tm, mem_read, mem_probe_write, mem_write};
    uint8_t buf[256];
    const size_t len = init_hdr(buf, pc, pc + 4u, 3u);
    emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_STORE, 8u, 0u, 1u, 2u, 0u, 0u, 0ULL);
    emit_rec(buf, 1u, (uint8_t)WAFEX_CIR3_OP_ATOMIC_RMW, 8u, 0u, 1u, 0u,
             (uint8_t)((AK_ADD << 4) | WAFEX_CIR3_FM_IMM_MODE), 0u, 7ULL);
    emit_rec(buf, 2u, (uint8_t)WAFEX_CIR3_OP_LOAD, 8u, 3u, 1u, 0u, 0u, 0u, 0ULL);
    uint8_t frame[SnapshotFrameSize];
    seed_frame(frame, pc, 0ULL, tm.base1, 10ULL, 0ULL, 0u, 0u, 0u);
    WafexColdIR2BResult res;
    assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 16u, &ops, &res) == 1);
    assert(res.status == WAFEX_CIR3_OK && res.committed_store == 2u);
    assert(rd64(frame + SnapshotGpr + 0u) == 10ULL);
    assert(rd64(frame + SnapshotGpr + 24u) == 17ULL);
    assert(rd64(tm.page) == 17ULL);
  }

  /* Partial overlap after Store fails closed with ERR_LOAD_AFTER_STORE */
  {
    TestMem tm;
    init_mem(&tm);
    wr64(tm.page, 0x1122334455667788ULL);
    WafexColdIRMemOps ops = {&tm, mem_read, mem_probe_write, mem_write};
    uint8_t buf[256];
    const size_t len = init_hdr(buf, pc, pc + 4u, 2u);
    emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_STORE, 8u, 0u, 1u, 2u, 0u, 0u, 0ULL);
    emit_rec(buf, 1u, (uint8_t)WAFEX_CIR3_OP_ATOMIC_RMW, 4u, 0u, 1u, 2u, (uint8_t)(AK_SWAP << 4), 0u, 0ULL);
    uint8_t frame[SnapshotFrameSize];
    seed_frame(frame, pc, 0ULL, tm.base1, 5ULL, 0ULL, 0u, 0u, 0u);
    WafexColdIR2BResult res;
    assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 16u, &ops, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_LOAD_AFTER_STORE && tm.write_calls == 0);
    assert(rd64(tm.page) == 0x1122334455667788ULL);
  }

  /* Multi-write zero-side-effect rollback when write #2 faults in Phase 3 */
  {
    TestMem tm;
    init_mem(&tm);
    tm.fail_write_at = 2;
    wr64(tm.page, 0x12345678ULL);
    wr64(tm.page2, 0xabcdef00ULL);
    WafexColdIRMemOps ops = {&tm, mem_read, mem_probe_write, mem_write};
    uint8_t buf[256];
    const size_t len = init_hdr(buf, pc, pc + 4u, 2u);
    emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_ATOMIC_RMW, 8u, 0u, 1u, 0u,
             (uint8_t)((AK_ADD << 4) | WAFEX_CIR3_FM_IMM_MODE), 0u, 0x100ULL);
    emit_rec(buf, 1u, (uint8_t)WAFEX_CIR3_OP_STORE, 8u, 0u, 2u, 3u, 0u, 0u, 0ULL);
    uint8_t frame[SnapshotFrameSize];
    uint8_t orig_frame[SnapshotFrameSize];
    seed_frame(frame, pc, 0ULL, tm.base1, tm.base2, 0x999ULL, 0x80u, 0x22u, 0x10u);
    memcpy(orig_frame, frame, sizeof(frame));
    WafexColdIR2BResult res;
    assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 16u, &ops, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_MEM_WRITE_FAULT && res.committed_store == 0u);
    /* Write #1 was rolled back to exact original value; write #2 never applied; frame untouched */
    assert(rd64(tm.page) == 0x12345678ULL);
    assert(rd64(tm.page2) == 0xabcdef00ULL);
    assert(memcmp(frame, orig_frame, sizeof(frame)) == 0);
  }

  /* Same-address Store + AtomicAdd rollback when write #2 faults restores pre-block M */
  {
    TestMem tm;
    init_mem(&tm);
    tm.fail_write_at = 2;
    wr64(tm.page, 0x7777ULL);
    WafexColdIRMemOps ops = {&tm, mem_read, mem_probe_write, mem_write};
    uint8_t buf[256];
    const size_t len = init_hdr(buf, pc, pc + 4u, 2u);
    emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_STORE, 8u, 0u, 1u, 2u, 0u, 0u, 0ULL);
    emit_rec(buf, 1u, (uint8_t)WAFEX_CIR3_OP_ATOMIC_RMW, 8u, 0u, 1u, 0u,
             (uint8_t)((AK_ADD << 4) | WAFEX_CIR3_FM_IMM_MODE), 0u, 1ULL);
    uint8_t frame[SnapshotFrameSize];
    seed_frame(frame, pc, 0ULL, tm.base1, 0x8888ULL, 0ULL, 0u, 0u, 0u);
    WafexColdIR2BResult res;
    assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 16u, &ops, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_MEM_WRITE_FAULT);
    assert(rd64(tm.page) == 0x7777ULL);
  }

  /* MAX_STORES cap: 16 atomic RMWs pass, 17 rejects */
  {
    TestMem tm;
    init_mem(&tm);
    WafexColdIRMemOps ops = {&tm, mem_read, mem_probe_write, mem_write};
    uint8_t buf[512];
    uint8_t frame[SnapshotFrameSize];
    seed_frame(frame, pc, 0ULL, tm.base1, 0ULL, 0ULL, 0u, 0u, 0u);
    WafexColdIR2BResult res;

    size_t len16 = init_hdr(buf, pc, pc + 4u, 16u);
    for (uint32_t i = 0; i < 16u; ++i) {
      emit_rec(buf, i, (uint8_t)WAFEX_CIR3_OP_ATOMIC_RMW, 8u, 0u, 1u, 0u,
               (uint8_t)((AK_ADD << 4) | WAFEX_CIR3_FM_IMM_MODE), 0u, 1ULL);
    }
    assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len16, 16u, &ops, &res) == 1);
    assert(res.status == WAFEX_CIR3_OK && res.committed_store == 16u);
    assert(rd64(tm.page) == 16ULL);
    assert(rd64(frame + SnapshotGpr + 0u) == 15ULL);

    seed_frame(frame, pc, 0ULL, tm.base1, 0ULL, 0ULL, 0u, 0u, 0u);
    size_t len17 = init_hdr(buf, pc, pc + 4u, 17u);
    for (uint32_t i = 0; i < 17u; ++i) {
      emit_rec(buf, i, (uint8_t)WAFEX_CIR3_OP_ATOMIC_RMW, 8u, 0u, 1u, 0u,
               (uint8_t)((AK_ADD << 4) | WAFEX_CIR3_FM_IMM_MODE), 0u, 1ULL);
    }
    assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len17, 16u, &ops, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_MULTI_STORE);
  }
}

static void test_strict_rejects(void) {
  const uint64_t pc = 0x704000ULL;
  TestMem tm;
  init_mem(&tm);
  WafexColdIRMemOps ops = {&tm, mem_read, mem_probe_write, mem_write};
  uint8_t frame[SnapshotFrameSize];
  seed_frame(frame, pc, 0ULL, tm.base1, 0ULL, 0ULL, 0u, 0u, 0u);
  uint8_t buf[256];
  WafexColdIR2BResult res;

  struct Case {
    uint8_t op, w, dst, src, src2, fm;
    uint16_t rsv;
    uint64_t imm;
    uint32_t exp;
  } cases[12] = {
    {WAFEX_CIR3_OP_ATOMIC_RMW, 3u, 0u, 1u, 2u, 0x00u, 0u, 0ULL, WAFEX_CIR3_ERR_BAD_WIDTH},
    {WAFEX_CIR3_OP_ATOMIC_RMW, 8u, 0u, 1u, 2u, 0x80u, 0u, 0ULL, WAFEX_CIR3_ERR_BAD_FLAGS_MODE},
    {WAFEX_CIR3_OP_ATOMIC_RMW, 8u, 0u, 1u, 2u, 0x02u, 0u, 0ULL, WAFEX_CIR3_ERR_BAD_FLAGS_MODE},
    {WAFEX_CIR3_OP_ATOMIC_RMW, 8u, 0u, 1u, 0u, 0x71u, 0u, 1ULL, WAFEX_CIR3_ERR_BAD_FLAGS_MODE},
    {WAFEX_CIR3_OP_ATOMIC_RMW, 8u, 0u, 1u, 2u, 0x70u, 0u, 0ULL, WAFEX_CIR3_ERR_BAD_OPERAND},
    {WAFEX_CIR3_OP_ATOMIC_RMW, 8u, 0u, 1u, 2u, 0x11u, 0u, 1ULL, WAFEX_CIR3_ERR_BAD_OPERAND},
    {WAFEX_CIR3_OP_ATOMIC_RMW, 8u, 0u, 1u, 2u, 0x10u, 0u, 1ULL, WAFEX_CIR3_ERR_BAD_OPERAND},
    {WAFEX_CIR3_OP_ATOMIC_RMW, 8u, 0u, 1u, 2u, 0x00u, 1u, 0ULL, WAFEX_CIR3_ERR_BAD_RESERVED},
    {WAFEX_CIR3_OP_CAS,        8u, 0u, 1u, 2u, 0x00u, 64u, 0ULL, WAFEX_CIR3_ERR_BAD_RESERVED},
    {WAFEX_CIR3_OP_CAS,        8u, 0u, 1u, 2u, 0x02u, 3u,  0ULL, WAFEX_CIR3_ERR_BAD_FLAGS_MODE},
    {WAFEX_CIR3_OP_CAS,        8u, 0u, 1u, 20u, 0x00u, 3u, 0ULL, WAFEX_CIR3_ERR_UNDEF_TEMP},
    {WAFEX_CIR3_OP_CAS,        8u, 0u, 1u, 2u, 0x00u, 20u, 0ULL, WAFEX_CIR3_ERR_UNDEF_TEMP},
  };
  for (size_t i = 0; i < 12u; ++i) {
    size_t len = init_hdr(buf, pc, pc + 4u, 1u);
    emit_rec(buf, 0u, cases[i].op, cases[i].w, cases[i].dst, cases[i].src,
             cases[i].src2, cases[i].fm, cases[i].rsv, cases[i].imm);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 16u, &ops, &res) == 0);
    assert(res.status == cases[i].exp);
  }
  /* Cross-page EA rejected cleanly */
  {
    seed_frame(frame, pc, 0ULL, tm.base1 + PAGE_SIZE - 4u, 0ULL, 0ULL, 0u, 0u, 0u);
    size_t len = init_hdr(buf, pc, pc + 4u, 1u);
    emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_ATOMIC_RMW, 8u, 0u, 1u, 2u, 0x00u, 0u, 0ULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 16u, &ops, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_BAD_EA);
  }
}

int main(void) {
  test_atomic_rmw_matrix();
  test_cas_and_ro_fault();
  test_forwarding_rollback_and_cap();
  test_strict_rejects();
  puts("PASS: H3-w410-atomic-rmw-test (op68/op69 w=1/2/4/8 all_kinds cas_eq_ne_ro_fault forward_rollback cap16 strict_reject=13)");
  return 0;
}
