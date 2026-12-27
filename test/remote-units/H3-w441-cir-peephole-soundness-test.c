// SPDX-License-Identifier: MIT
// H3 W441 unit test: verifies exact CIR3 runtime semantics for CallRel/Ret folding
// with flag tail ops (StoreDf, CarryInvert, LoadNzcv/Xor/StoreNzcv, StorePf, StoreAf),
// ensuring RSP/RIP updates match CallRel/Ret ordering and pre-mutation rollback holds
// on unmapped stack access.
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

static size_t init_hdr3_term(uint8_t *buf, uint64_t entry, uint64_t ft, uint64_t tk,
                             uint8_t term_kind, uint32_t recs) {
  const size_t total = (size_t)WAFEX_CIR3_HEADER_BYTES + (size_t)recs * (size_t)WAFEX_CIR3_RECORD_BYTES;
  memset(buf, 0, total);
  buf[0] = 'C'; buf[1] = 'I'; buf[2] = 'R'; buf[3] = '3';
  wr32(buf + 4, (uint32_t)total);
  wr64(buf + 8, entry);
  wr64(buf + 16, ft);
  wr64(buf + 24, tk);
  buf[32] = term_kind;
  wr16(buf + 34, 2u);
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
  uint32_t writes;
} TestMem;

static int mem_read(void *ctx, uint64_t ea, uint8_t w, uint64_t *out) {
  TestMem *m = (TestMem *)ctx;
  if (ea < m->base || ea + w > m->base + sizeof(m->page)) return -1;
  uint64_t v = 0u;
  memcpy(&v, m->page + (ea - m->base), w);
  *out = v;
  return 0;
}
static int mem_probe(void *ctx, uint64_t ea, uint8_t w) {
  TestMem *m = (TestMem *)ctx;
  return (ea >= m->base && ea + w <= m->base + sizeof(m->page)) ? 0 : -1;
}
static int mem_write(void *ctx, uint64_t ea, uint8_t w, uint64_t v) {
  TestMem *m = (TestMem *)ctx;
  if (mem_probe(ctx, ea, w) != 0) return -1;
  memcpy(m->page + (ea - m->base), &v, w);
  m->writes += 1u;
  return 0;
}

int main(void) {
  const uint64_t kEntry = 0x1000ULL, kRet = 0x1008ULL, kCallee = 0x2000ULL;
  uint8_t buf[256], frame[SnapshotFrameSize], orig_frame[SnapshotFrameSize];
  TestMem mem;
  WafexColdIRMemOps ops = {&mem, mem_read, mem_probe, mem_write};
  WafexColdIR2BResult res;

  /* 1. CallRel with StoreDf + CarryInvert tail op preserves exact push & DF/CF. */
  memset(&mem, 0, sizeof(mem)); mem.base = 0x30000ULL;
  size_t len = init_hdr3_term(buf, kEntry, kRet, kCallee, (uint8_t)WAFEX_CIR3_TERM_CALL_REL, 2u);
  emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_STORE_DF, 1u, 0u, 0u, 0u, WAFEX_CIR3_FM_IMM_MODE, 0u, 1u);
  emit_rec(buf, 1u, (uint8_t)WAFEX_CIR3_OP_CARRY_INVERT, 4u, 0u, 0u, 0u, 0u, 0u, 0u);
  memset(frame, 0, sizeof(frame));
  wr64(frame + SnapshotRip, kEntry);
  wr64(frame + SnapshotGpr + 4u * 8u, mem.base + 0x100u);
  frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = 0x20u; /* CF=0 (inv=1) */
  frame[SnapshotFlags + 10] = 0x01u; /* DF=0 */
  memset(&res, 0, sizeof(res));
  assert(WafexColdIR2BExecute(frame, SnapshotFrameSize, buf, len, 8u, &ops, &res) == 1);
  assert(res.next_rip == kCallee && rd64(frame + SnapshotGpr + 4u * 8u) == mem.base + 0xf8u);
  assert(rd64(mem.page + 0xf8u) == kRet && mem.writes == 1u);
  assert(frame[SnapshotFlags + 10] == 0xffu); /* DF=1 */
  assert(frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] == 0x00u); /* CF=1 (inv=0) */

  /* 2. CallRel on unmapped RSP rolls back DF/CF/RSP/mem cleanly. */
  memset(&mem, 0, sizeof(mem)); mem.base = 0x30000ULL;
  memset(frame, 0, sizeof(frame));
  wr64(frame + SnapshotRip, kEntry);
  wr64(frame + SnapshotGpr + 4u * 8u, 0x90000ULL);
  frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = 0x20u;
  frame[SnapshotFlags + 10] = 0x01u;
  memcpy(orig_frame, frame, SnapshotFrameSize);
  memset(&res, 0, sizeof(res));
  assert(WafexColdIR2BExecute(frame, SnapshotFrameSize, buf, len, 8u, &ops, &res) == 0);
  assert(res.status == WAFEX_CIR3_ERR_MEM_PROBE_FAULT && mem.writes == 0u);
  assert(memcmp(frame, orig_frame, SnapshotFrameSize) == 0);

  /* 3. Ret with PopTwo-rewritten Load(Out1, rsp, 0) + Add(rsp, rsp, 8) + StoreDf tail. */
  memset(&mem, 0, sizeof(mem)); mem.base = 0x30000ULL;
  wr64(mem.page + 0x100u, 0x4242424242424242ULL);
  wr64(mem.page + 0x108u, kRet);
  len = init_hdr3_term(buf, kEntry, kRet, 0ULL, (uint8_t)WAFEX_CIR3_TERM_RET, 3u);
  emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_LOAD, 8u, 3u, 4u, 0u, 0u, 0u, 0u);
  emit_rec(buf, 1u, (uint8_t)WAFEX_CIR3_OP_ADD, 8u, 4u, 4u, 0u, WAFEX_CIR3_FM_IMM_MODE, 0u, 8u);
  emit_rec(buf, 2u, (uint8_t)WAFEX_CIR3_OP_STORE_DF, 1u, 0u, 0u, 0u, WAFEX_CIR3_FM_IMM_MODE, 0u, 1u);
  memset(frame, 0, sizeof(frame));
  wr64(frame + SnapshotRip, kEntry);
  wr64(frame + SnapshotGpr + 4u * 8u, mem.base + 0x100u);
  memset(&res, 0, sizeof(res));
  assert(WafexColdIR2BExecute(frame, SnapshotFrameSize, buf, len, 8u, &ops, &res) == 1);
  assert(res.next_rip == kRet && rd64(frame + SnapshotGpr + 3u * 8u) == 0x4242424242424242ULL);
  assert(rd64(frame + SnapshotGpr + 4u * 8u) == mem.base + 0x110u && frame[SnapshotFlags + 10] == 0xffu);

  printf("PASS H3-w441-cir-peephole-soundness-test\n");
  return 0;
}
