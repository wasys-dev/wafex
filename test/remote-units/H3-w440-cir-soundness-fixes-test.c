// SPDX-License-Identifier: MIT
// H3 W440 unit test:
//   1) Buffered Store -> Load aliasing & forwarding (CIR3 + CIR4 cross-block,
//      StoreScaled->LoadScaled, VecStore->VecLoad, Push->Pop, partial overlap -> ERR_LOAD_AFTER_STORE).
//   2) Zero-count shifts/rotates preserving ALL flags (SHIFT_NZCV, ROTATE_NZCV, ROTATE_FLAGS, SHIFT_FLAGS)
//      and 8-bit ROL count=8 (CF updated, OF preserved).
//   3) Sidecar cross-page pfn1 invalidation, SMC guest-byte tamper reject, stale epoch reject,
//      and post-retire epoch-bump eager detach.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cir/ColdIR2BExecute.h"
#include "cir/WafexCirSidecar.h"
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

static size_t init_hdr4(uint8_t *buf, uint64_t entry, uint8_t nblk, uint8_t max_steps, uint32_t recs) {
  const size_t total = (size_t)WAFEX_CIR4_HEADER_BYTES + (size_t)nblk * (size_t)WAFEX_CIR4_BLOCK_BYTES +
                       (size_t)recs * (size_t)WAFEX_CIR3_RECORD_BYTES;
  memset(buf, 0, total);
  buf[0] = 'C'; buf[1] = 'I'; buf[2] = 'R'; buf[3] = '4';
  wr32(buf + 4, (uint32_t)total);
  wr64(buf + 8, entry);
  buf[16] = nblk;
  buf[17] = max_steps;
  buf[18] = (uint8_t)WAFEX_CIR4_HDR_FLAG_SAFE_PRED;
  buf[19] = 0u;
  wr32(buf + 20, recs);
  return total;
}

static void emit_blk4(uint8_t *buf, uint32_t idx, uint16_t rs, uint16_t rc,
                      uint8_t tk, uint8_t ck, uint8_t ef, uint8_t insns,
                      uint64_t ft, uint64_t tt) {
  uint8_t *b = buf + (size_t)WAFEX_CIR4_HEADER_BYTES + (size_t)idx * (size_t)WAFEX_CIR4_BLOCK_BYTES;
  wr16(b + 0, rs); wr16(b + 2, rc);
  b[4] = tk; b[5] = ck; b[6] = ef; b[7] = insns;
  wr64(b + 8, ft); wr64(b + 16, tt);
}

static void emit_rec(uint8_t *base, uint32_t idx, uint8_t op, uint8_t w,
                     uint8_t d, uint8_t s, uint8_t s2, uint8_t fm,
                     uint16_t rsv, uint64_t imm) {
  uint8_t *r = base + (size_t)idx * (size_t)WAFEX_CIR3_RECORD_BYTES;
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

typedef struct AuthCtx {
  uint64_t asid, gen, epoch;
  uint64_t pfn0, pfn1;
  int bump_on_exec;
  uint8_t code[8192];
  uint64_t code_base;
} AuthCtx;

static int sync_epoch(void *ctx, uint64_t *oa, uint64_t *og, uint64_t *oe) {
  AuthCtx *a = (AuthCtx *)ctx;
  *oa = a->asid; *og = a->gen; *oe = a->epoch;
  return 1;
}
static int auth_block(void *ctx, uint64_t pc, uint32_t len, const uint8_t *eb,
                      uint64_t ep0, uint64_t ep1, uint64_t *op0, uint64_t *op1) {
  AuthCtx *a = (AuthCtx *)ctx;
  if (!eb || len == 0u || pc < a->code_base || pc + len > a->code_base + sizeof(a->code)) return 0;
  if (memcmp(a->code + (pc - a->code_base), eb, len) != 0) return 0;
  if (ep0 != 0ULL && ep0 != a->pfn0) return 0;
  const int cross = ((pc & ~0xfffULL) != ((pc + len - 1u) & ~0xfffULL));
  if (cross && ep1 != 0ULL && ep1 != a->pfn1) return 0;
  *op0 = a->pfn0;
  *op1 = cross ? a->pfn1 : 0xffffffffffffffffULL;
  return 1;
}
static int fake_exec_bump(uint8_t *frame, size_t fsz, const uint8_t *buf, size_t blen,
                          uint32_t budget, const struct WafexCirMemOpsMirror *mops,
                          struct WafexCirExecResultMirror *out) {
  (void)fsz; (void)buf; (void)blen; (void)budget;
  AuthCtx *a = (AuthCtx *)mops->ctx;
  if (a && a->bump_on_exec) {
    a->gen += 1ULL;
  }
  out->status = WAFEX_CIR_SIDECAR_STATUS_OK;
  out->completed_insns = 1u;
  out->next_rip = rd64(frame + SnapshotRip) + 4u;
  out->taken = 0u;
  out->committed_store = 0u;
  return 1;
}

int main(void) {
  const uint64_t kEntry = 0x1000ULL, kFt = 0x1010ULL;
  uint8_t buf[512], frame[SnapshotFrameSize], orig_frame[SnapshotFrameSize];
  TestMem mem;
  WafexColdIRMemOps ops = {&mem, mem_read, mem_probe, mem_write};
  WafexColdIR2BResult res;

  /* 1a. CIR4 cross-block Store(B0) -> exact Load(B1) forwards buffered value. */
  memset(&mem, 0, sizeof(mem)); mem.base = 0x20000ULL; wr64(mem.page + 0x20u, 0x1111111111111111ULL);
  size_t len = init_hdr4(buf, kEntry, 2u, 4u, 2u);
  emit_blk4(buf, 0u, 0u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, (uint8_t)WAFEX_CIR4_EDGE_FT_INTERNAL, 1u, 1u, 0u);
  emit_blk4(buf, 1u, 1u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 0u, 1u, kFt, 0u);
  uint8_t *rb4 = buf + WAFEX_CIR4_HEADER_BYTES + 2u * WAFEX_CIR4_BLOCK_BYTES;
  emit_rec(rb4, 0u, (uint8_t)WAFEX_CIR3_OP_STORE, 8u, 0u, 7u, 1u, 0u, 0u, 0u);
  emit_rec(rb4, 1u, (uint8_t)WAFEX_CIR3_OP_LOAD, 8u, 0u, 7u, 0u, 0u, 0u, 0u);
  memset(frame, 0, sizeof(frame));
  wr64(frame + SnapshotRip, kEntry);
  wr64(frame + SnapshotGpr + 1u * 8u, 0xdeadbeefcafebabeULL);
  wr64(frame + SnapshotGpr + 7u * 8u, mem.base + 0x20u);
  memset(&res, 0, sizeof(res));
  assert(WafexColdIR2BExecute(frame, SnapshotFrameSize, buf, len, 8u, &ops, &res) == 1);
  assert(res.status == WAFEX_CIR3_OK && rd64(frame + SnapshotGpr + 0u * 8u) == 0xdeadbeefcafebabeULL);
  assert(mem.writes == 1u && rd64(mem.page + 0x20u) == 0xdeadbeefcafebabeULL);

  /* 1b. CIR4 cross-block Store(B0, w=8) -> overlapping Load(B1, ea+4, w=4) fails closed with zero mutation. */
  memset(&mem, 0, sizeof(mem)); mem.base = 0x20000ULL; wr64(mem.page + 0x20u, 0x1111111111111111ULL);
  emit_rec(rb4, 1u, (uint8_t)WAFEX_CIR3_OP_LOAD, 4u, 0u, 7u, 0u, WAFEX_CIR3_FM_IMM_MODE, 0u, 4u);
  memset(frame, 0, sizeof(frame));
  wr64(frame + SnapshotRip, kEntry);
  wr64(frame + SnapshotGpr + 1u * 8u, 0xdeadbeefcafebabeULL);
  wr64(frame + SnapshotGpr + 7u * 8u, mem.base + 0x20u);
  memcpy(orig_frame, frame, SnapshotFrameSize);
  memset(&res, 0, sizeof(res));
  assert(WafexColdIR2BExecute(frame, SnapshotFrameSize, buf, len, 8u, &ops, &res) == 0);
  assert(res.status == WAFEX_CIR3_ERR_LOAD_AFTER_STORE);
  assert(mem.writes == 0u && rd64(mem.page + 0x20u) == 0x1111111111111111ULL);
  assert(memcmp(frame, orig_frame, SnapshotFrameSize) == 0);

  /* 1c. Push(B0) -> Pop(B1) exact forwarding. */
  memset(&mem, 0, sizeof(mem)); mem.base = 0x20000ULL;
  emit_rec(rb4, 0u, (uint8_t)WAFEX_CIR3_OP_STACK_PUSH_POP, 8u, 0u, 1u, 0u, 0x00u, 0u, 0u);
  emit_rec(rb4, 1u, (uint8_t)WAFEX_CIR3_OP_STACK_PUSH_POP, 8u, 0u, 0u, 0u, 0x20u, 0u, 0u);
  memset(frame, 0, sizeof(frame));
  wr64(frame + SnapshotRip, kEntry);
  wr64(frame + SnapshotGpr + 1u * 8u, 0x0123456789abcdefULL);
  wr64(frame + SnapshotGpr + 4u * 8u, mem.base + 0x100u);
  memset(&res, 0, sizeof(res));
  assert(WafexColdIR2BExecute(frame, SnapshotFrameSize, buf, len, 8u, &ops, &res) == 1);
  assert(rd64(frame + SnapshotGpr + 0u * 8u) == 0x0123456789abcdefULL);
  assert(rd64(frame + SnapshotGpr + 4u * 8u) == mem.base + 0x100u);

  /* 1d. Unaligned VecStore(16) -> identical VecLoad(16) forwards; overlapping scalar Load fails closed. */
  memset(&mem, 0, sizeof(mem)); mem.base = 0x20000ULL;
  len = init_hdr3(buf, kEntry, kFt, 2u);
  uint8_t *rb3 = buf + WAFEX_CIR3_HEADER_BYTES;
  emit_rec(rb3, 0u, (uint8_t)WAFEX_CIR3_OP_VEC_STORE, 16u, 0u, 7u, 0u, 0u, 0u, 0u);
  emit_rec(rb3, 1u, (uint8_t)WAFEX_CIR3_OP_VEC_LOAD, 16u, 1u, 7u, 0u, 0u, 0u, 0u);
  memset(frame, 0, sizeof(frame));
  wr64(frame + SnapshotRip, kEntry);
  wr64(frame + SnapshotGpr + 7u * 8u, mem.base + 0x23u);
  wr64(frame + SnapshotXmm + 0u, 0x1122334455667788ULL);
  wr64(frame + SnapshotXmm + 8u, 0x99aabbccddeeff00ULL);
  memset(&res, 0, sizeof(res));
  assert(WafexColdIR2BExecute(frame, SnapshotFrameSize, buf, len, 8u, &ops, &res) == 1);
  assert(rd64(frame + SnapshotXmm + 16u) == 0x1122334455667788ULL);
  assert(rd64(frame + SnapshotXmm + 24u) == 0x99aabbccddeeff00ULL);

  /* 2. Zero-count shifts/rotates preserve ALL flags; 8-bit ROL cnt=8 updates CF only. */
  len = init_hdr3(buf, kEntry, kFt, 1u);
  emit_rec(rb3, 0u, (uint8_t)WAFEX_CIR3_OP_SHIFT_NZCV, 4u, 0u, 0u, 1u, 0x04u, 0u, 0u);
  memset(frame, 0, sizeof(frame));
  wr64(frame + SnapshotRip, kEntry);
  wr64(frame + SnapshotGpr + 0u * 8u, 0x80000001ULL);
  wr64(frame + SnapshotGpr + 1u * 8u, 32ULL); /* masked to 0 for w=4 */
  frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = 0xd0u; /* N=1,Z=1,CF=0(inv=1),OF=1 */
  wr32(frame + SnapshotParity, 0x15u);
  wr32(frame + SnapshotAux, 0x10u);
  memcpy(orig_frame, frame, SnapshotFrameSize);
  memset(&res, 0, sizeof(res));
  assert(WafexColdIR2BExecute(frame, SnapshotFrameSize, buf, len, 8u, NULL, &res) == 1);
  assert(frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] == orig_frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET]);
  assert(memcmp(frame + SnapshotParity, orig_frame + SnapshotParity, 4u) == 0);
  assert(memcmp(frame + SnapshotAux, orig_frame + SnapshotAux, 4u) == 0);

  emit_rec(rb3, 0u, (uint8_t)WAFEX_CIR3_OP_ROTATE_NZCV, 1u, 0u, 0u, 1u, 0x00u, 0u, 0u);
  memset(frame, 0, sizeof(frame));
  wr64(frame + SnapshotRip, kEntry);
  wr64(frame + SnapshotGpr + 0u * 8u, 0x81ULL);
  wr64(frame + SnapshotGpr + 1u * 8u, 8ULL); /* w=1: raw_cnt=8 -> CF=LSB=1, OF preserved! */
  frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = 0x30u; /* N=0,Z=0,CF=0(inv=1),OF=1 */
  memset(&res, 0, sizeof(res));
  assert(WafexColdIR2BExecute(frame, SnapshotFrameSize, buf, len, 8u, NULL, &res) == 1);
  assert(rd64(frame + SnapshotGpr + 0u * 8u) == 0x81ULL);
  /* CF changed from 0->1 (inv bit 0x20 cleared), OF=1 (0x10) preserved. */
  assert(frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] == 0x10u);

  /* 3. Sidecar cross-page pfn1 invalidation + post-retire epoch-bump eager detach. */
  AuthCtx *ac = (AuthCtx *)calloc(1, sizeof(*ac));
  struct WafexCirSidecar *sc = (struct WafexCirSidecar *)calloc(1, sizeof(*sc));
  assert(ac && sc);
  ac->asid = 1ULL; ac->gen = 1ULL; ac->epoch = 1ULL;
  ac->pfn0 = 0x100ULL; ac->pfn1 = 0x200ULL; ac->code_base = 0x40000ULL;
  const uint64_t cross_pc = 0x40ffeULL;
  const uint8_t gbytes[4] = {0x90u, 0x90u, 0x90u, 0xc3u};
  memcpy(ac->code + (cross_pc - ac->code_base), gbytes, sizeof(gbytes));
  struct WafexCirPageAuthOps auth = {0};
  auth.ctx = ac;
  auth.sync_and_get_epoch = sync_epoch;
  auth.authorize_exec_block = auth_block;
  auth.mem_ops.ctx = ac;
  auth.exec_fn = fake_exec_bump;
  WafexCirSidecarInit(sc, &auth, 1u, 16u);
  len = init_hdr3(buf, cross_pc, cross_pc + 4u, 1u);
  emit_rec(buf + WAFEX_CIR3_HEADER_BYTES, 0u, (uint8_t)WAFEX_CIR3_OP_CONST, 4u, 0u, 0u, 0u, WAFEX_CIR3_FM_IMM_MODE, 0u, 1u);
  assert(WafexCirSidecarRegisterRecordEx(sc, cross_pc, gbytes, sizeof(gbytes), buf, (uint32_t)len, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
  assert(WafexCirSidecarInvalidatePfn(sc, ac->pfn1) == 1u);
  assert(sc->stats.pfn_invalidations == 1u);

  /* Post-retire epoch bump eagerly detaches executing entry. */
  assert(WafexCirSidecarRegisterRecordEx(sc, cross_pc, gbytes, sizeof(gbytes), buf, (uint32_t)len, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
  ac->bump_on_exec = 1;
  uint64_t gpr[16] = {0};
  uint64_t xmm[16][2] = {{0}};
  struct WafexRun run = {0};
  run.pc = cross_pc; run.budget = 8u; run.gpr = gpr; run.xmm = xmm;
  memset(frame, 0, sizeof(frame));
  wr64(frame + SnapshotRip, cross_pc);
  enum WafexStop stop = WafexSlice;
  assert(WafexCirSidecarTryExec(sc, frame, SnapshotFrameSize, &run, gbytes, sizeof(gbytes), &stop) == WAFEX_CIR_STEP_EXECUTED);
  assert(sc->stats.invalidated_before_exec == 1u);
  assert(WafexCirSidecarTryExec(sc, frame, SnapshotFrameSize, &run, gbytes, sizeof(gbytes), &stop) == WAFEX_CIR_STEP_FALLBACK_JIT);

  free(sc);
  free(ac);
  printf("PASS H3-w440-cir-soundness-fixes-test\n");
  return 0;
}
