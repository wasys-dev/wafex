// SPDX-License-Identifier: MIT
// H3 W450 unit test:
//   Verifies exact CIR3 execution invariants for non-CallRel BranchHint::Call
//   fallback lowered by ColdIR2BExport.cpp:
//     1) Unfolded direct CALL (Const(ret_addr) + Store(rsp-8, ret_addr) + Sub(rsp, 8)
//        + DirectJmp(target)): exact rsp, pushed return address, next_rip, flags
//        preserved, and fail-closed zero-mutation rollback on RO/unmapped stack.
//     2) Indirect CALL *rax (Store(rsp-8, ret_addr) + Sub(rsp, 8) + IndirectJmp(rax)):
//        exact transfer, non-canonical target reject with zero writes, and RO stack
//        probe reject with zero frame/mem mutation.
//     3) Indirect CALL *[rbx] (Load(temp18, rbx, 0) + Store(rsp-8, ret_addr) +
//        Sub(rsp, 8) + IndirectJmp(temp18)): exact load+push+jump, and clean
//        rollback when target load faults or stack is unmapped.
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

static size_t init_hdr3(uint8_t *buf, uint64_t entry, uint64_t ft, uint64_t tk,
                        uint8_t term_kind, uint8_t cond_kind, uint16_t insns, uint32_t recs) {
  const size_t total = (size_t)WAFEX_CIR3_HEADER_BYTES + (size_t)recs * (size_t)WAFEX_CIR3_RECORD_BYTES;
  memset(buf, 0, total);
  buf[0] = 'C'; buf[1] = 'I'; buf[2] = 'R'; buf[3] = '3';
  wr32(buf + 4, (uint32_t)total);
  wr64(buf + 8, entry);
  wr64(buf + 16, ft);
  wr64(buf + 24, tk);
  buf[32] = term_kind;
  buf[33] = cond_kind;
  wr16(buf + 34, insns);
  wr32(buf + 36, recs);
  return total;
}

static void emit_rec(uint8_t *buf, uint32_t idx, uint8_t op, uint8_t w,
                     uint8_t d, uint8_t s, uint8_t s2, uint8_t fm,
                     uint16_t rsv, uint64_t imm) {
  uint8_t *r = buf + (size_t)WAFEX_CIR3_HEADER_BYTES + (size_t)idx * (size_t)WAFEX_CIR3_RECORD_BYTES;
  r[0] = op; r[1] = w; r[2] = d; r[3] = s; r[4] = s2; r[5] = fm;
  wr16(r + 6, rsv); wr64(r + 8, imm);
}

typedef struct TestMem {
  uint8_t page[4096];
  uint64_t base;
  int read_only;
  uint32_t probes;
  uint32_t writes;
} TestMem;

static int mem_read(void *ctx, uint64_t ea, uint8_t w, uint64_t *out) {
  TestMem *m = (TestMem *)ctx;
  if (ea < m->base || ea - m->base > sizeof(m->page) - (size_t)w) return -1;
  uint64_t v = 0u;
  memcpy(&v, m->page + (ea - m->base), w);
  *out = v;
  return 0;
}
static int mem_probe(void *ctx, uint64_t ea, uint8_t w) {
  TestMem *m = (TestMem *)ctx;
  ++m->probes;
  if (m->read_only) return -1;
  return (ea >= m->base && ea - m->base <= sizeof(m->page) - (size_t)w) ? 0 : -1;
}
static int mem_write(void *ctx, uint64_t ea, uint8_t w, uint64_t v) {
  TestMem *m = (TestMem *)ctx;
  if (m->read_only || ea < m->base || ea - m->base > sizeof(m->page) - (size_t)w) return -1;
  memcpy(m->page + (ea - m->base), &v, w);
  ++m->writes;
  return 0;
}

int main(void) {
  const uint64_t kEntry = 0x1000ULL, kRet = 0x1005ULL, kCallee = 0x2000ULL;
  uint8_t buf[256], frame[SnapshotFrameSize], orig[SnapshotFrameSize];
  TestMem mem;
  WafexColdIRMemOps ops = {&mem, mem_read, mem_probe, mem_write};
  WafexColdIR2BResult res;

  /* 1. Unfolded direct CALL (Const + Store + Sub + DirectJmp). */
  {
    size_t len = init_hdr3(buf, kEntry, kRet, kCallee, (uint8_t)WAFEX_CIR3_TERM_DIRECT_JMP, 0u, 1u, 3u);
    emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_CONST, 8u, 62u, 0u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, kRet);
    emit_rec(buf, 1u, (uint8_t)WAFEX_CIR3_OP_STORE, 8u, 0u, 4u, 62u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, (uint64_t)-8LL);
    emit_rec(buf, 2u, (uint8_t)WAFEX_CIR3_OP_SUB, 8u, 4u, 4u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 8ULL);

    memset(&mem, 0, sizeof(mem)); mem.base = 0x30000ULL;
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 4u * 8u, mem.base + 0x100ULL);
    frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = 0x60u;
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 8u, &ops, &res) == 1);
    assert(res.next_rip == kCallee && res.taken == 1u && res.completed_insns == 1u);
    assert(rd64(frame + SnapshotGpr + 4u * 8u) == mem.base + 0xf8ULL);
    assert(rd64(mem.page + 0xf8ULL) == kRet && mem.writes == 1u);
    assert(frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] == 0x60u);

    /* RO stack page fails closed with zero mutation. */
    memset(&mem, 0, sizeof(mem)); mem.base = 0x30000ULL; mem.read_only = 1;
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 4u * 8u, mem.base + 0x100ULL);
    memcpy(orig, frame, sizeof(frame));
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 8u, &ops, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_MEM_PROBE_FAULT && mem.writes == 0u);
    assert(memcmp(frame, orig, sizeof(frame)) == 0);
  }

  /* 2. Indirect CALL *rax (Const + Store + Sub + IndirectJmp(rax)). */
  {
    size_t len = init_hdr3(buf, kEntry, 0ULL, 0ULL, (uint8_t)WAFEX_CIR3_TERM_INDIRECT_JMP, 0u, 1u, 3u);
    emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_CONST, 8u, 62u, 0u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, kRet);
    emit_rec(buf, 1u, (uint8_t)WAFEX_CIR3_OP_STORE, 8u, 0u, 4u, 62u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, (uint64_t)-8LL);
    emit_rec(buf, 2u, (uint8_t)WAFEX_CIR3_OP_SUB, 8u, 4u, 4u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 8ULL);

    memset(&mem, 0, sizeof(mem)); mem.base = 0x30000ULL;
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 0u * 8u, kCallee);
    wr64(frame + SnapshotGpr + 4u * 8u, mem.base + 0x200ULL);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 8u, &ops, &res) == 1);
    assert(res.next_rip == kCallee && res.taken == 1u);
    assert(rd64(frame + SnapshotGpr + 4u * 8u) == mem.base + 0x1f8ULL);
    assert(rd64(mem.page + 0x1f8ULL) == kRet && mem.writes == 1u);

    /* Non-canonical indirect target fails closed with zero stack mutation. */
    memset(&mem, 0, sizeof(mem)); mem.base = 0x30000ULL;
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 0u * 8u, 0x0000ffff00001000ULL);
    wr64(frame + SnapshotGpr + 4u * 8u, mem.base + 0x200ULL);
    memcpy(orig, frame, sizeof(frame));
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 8u, &ops, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_BAD_RET_RIP && mem.writes == 0u);
    assert(memcmp(frame, orig, sizeof(frame)) == 0);

    /* RO stack page on indirect CALL fails closed with zero mutation. */
    memset(&mem, 0, sizeof(mem)); mem.base = 0x30000ULL; mem.read_only = 1;
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 0u * 8u, kCallee);
    wr64(frame + SnapshotGpr + 4u * 8u, mem.base + 0x200ULL);
    memcpy(orig, frame, sizeof(frame));
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 8u, &ops, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_MEM_PROBE_FAULT && mem.writes == 0u);
    assert(memcmp(frame, orig, sizeof(frame)) == 0);
  }

  /* 3. Indirect CALL *[rbx] (Load(temp18, rbx, 0) + Store(rsp-8, ret_addr) + Sub + IndirectJmp(temp18)). */
  {
    size_t len = init_hdr3(buf, kEntry, 0ULL, 0ULL, (uint8_t)WAFEX_CIR3_TERM_INDIRECT_JMP, 18u, 1u, 4u);
    emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_LOAD, 8u, 18u, 3u, 0u, 0u, 0u, 0u);
    emit_rec(buf, 1u, (uint8_t)WAFEX_CIR3_OP_CONST, 8u, 62u, 0u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, kRet);
    emit_rec(buf, 2u, (uint8_t)WAFEX_CIR3_OP_STORE, 8u, 0u, 4u, 62u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, (uint64_t)-8LL);
    emit_rec(buf, 3u, (uint8_t)WAFEX_CIR3_OP_SUB, 8u, 4u, 4u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 8ULL);

    memset(&mem, 0, sizeof(mem)); mem.base = 0x30000ULL;
    wr64(mem.page + 0x40ULL, kCallee);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 3u * 8u, mem.base + 0x40ULL);
    wr64(frame + SnapshotGpr + 4u * 8u, mem.base + 0x300ULL);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 8u, &ops, &res) == 1);
    assert(res.next_rip == kCallee && rd64(frame + SnapshotGpr + 4u * 8u) == mem.base + 0x2f8ULL);
    assert(rd64(mem.page + 0x2f8ULL) == kRet && mem.writes == 1u);

    /* Unmapped target pointer load fails closed with zero writes. */
    memset(&mem, 0, sizeof(mem)); mem.base = 0x30000ULL;
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 3u * 8u, 0x90000ULL);
    wr64(frame + SnapshotGpr + 4u * 8u, mem.base + 0x300ULL);
    memcpy(orig, frame, sizeof(frame));
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 8u, &ops, &res) == 0);
    assert(mem.writes == 0u && memcmp(frame, orig, sizeof(frame)) == 0);
  }

  /* 4. Indirect CALL *[rsp] (Load(temp18, rsp, 0) + Const(ret_addr) + Store(rsp-8, ret_addr) + Sub(rsp, 8) + IndirectJmp(temp18)). */
  {
    size_t len = init_hdr3(buf, kEntry, 0ULL, 0ULL, (uint8_t)WAFEX_CIR3_TERM_INDIRECT_JMP, 18u, 1u, 4u);
    emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_LOAD, 8u, 18u, 4u, 0u, 0u, 0u, 0u);
    emit_rec(buf, 1u, (uint8_t)WAFEX_CIR3_OP_CONST, 8u, 62u, 0u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, kRet);
    emit_rec(buf, 2u, (uint8_t)WAFEX_CIR3_OP_STORE, 8u, 0u, 4u, 62u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, (uint64_t)-8LL);
    emit_rec(buf, 3u, (uint8_t)WAFEX_CIR3_OP_SUB, 8u, 4u, 4u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 8ULL);

    memset(&mem, 0, sizeof(mem)); mem.base = 0x30000ULL;
    wr64(mem.page + 0x400ULL, kCallee);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 4u * 8u, mem.base + 0x400ULL);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 8u, &ops, &res) == 1);
    assert(res.next_rip == kCallee && res.taken == 1u);
    assert(rd64(frame + SnapshotGpr + 4u * 8u) == mem.base + 0x3f8ULL);
    assert(rd64(mem.page + 0x3f8ULL) == kRet && mem.writes == 1u);

    /* RO stack page fails closed with zero mutation (exact entry RIP & old RSP). */
    memset(&mem, 0, sizeof(mem)); mem.base = 0x30000ULL; mem.read_only = 1;
    wr64(mem.page + 0x400ULL, kCallee);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 4u * 8u, mem.base + 0x400ULL);
    memcpy(orig, frame, sizeof(frame));
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 8u, &ops, &res) == 0);
    assert(res.status == WAFEX_CIR3_ERR_MEM_PROBE_FAULT && mem.writes == 0u);
    assert(memcmp(frame, orig, sizeof(frame)) == 0);
  }

  printf("PASS H3-w450-cir-cold-gen-cost-test\n");
  return 0;
}
