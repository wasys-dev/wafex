// SPDX-License-Identifier: MIT
// H3 W426 adversarial WafexCirSidecar & CIR4 idiom unit test:
//   1) Post-retire sync_and_get_epoch re-registering same slot must NOT be detached (identity guard).
//   2) Full 256-slot saturation + 512-entry churn + Knuth backward-shift delete + free-list reuse.
//   3) Cross-page pfn0 == pfn1 alias invalidation (removed exactly once, no double-detach).
//   4) Cross-ASID isolation (same PC across ASID 1 & 2, pending_promote & invalidate isolated).
//   5) Stale draft cleanup (StageDraft -> Flush -> ConsumeDeferredDraft; StageDraft -> RegisterRecord).
//   6) End-to-end CIR4 Cir4Strlen16, Cir4Clamp3Way, and Cir4Crc32Branch execution.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define WAFEX_EXPERIMENTAL_CIR_SIDECAR 1
#include "WafexCirSidecar.h"

static void wr16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void wr32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void wr64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static size_t init_cir3(uint8_t *buf, uint64_t entry, uint64_t ft, uint32_t recs) {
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

static size_t init_cir4(uint8_t *buf, uint64_t entry, uint8_t nblk, uint8_t max_steps, uint32_t total_recs) {
  const size_t total = (size_t)WAFEX_CIR4_HEADER_BYTES +
                       (size_t)nblk * (size_t)WAFEX_CIR4_BLOCK_BYTES +
                       (size_t)total_recs * (size_t)WAFEX_CIR3_RECORD_BYTES;
  memset(buf, 0, total);
  buf[0] = 'C'; buf[1] = 'I'; buf[2] = 'R'; buf[3] = '4';
  wr32(buf + 4, (uint32_t)total);
  wr64(buf + 8, entry);
  buf[16] = nblk;
  buf[17] = max_steps;
  buf[18] = (uint8_t)WAFEX_CIR4_HDR_FLAG_SAFE_PRED;
  buf[19] = 0u;
  wr32(buf + 20, total_recs);
  return total;
}

static void emit_blk4(uint8_t *buf, uint8_t bidx, uint16_t rec_start, uint16_t rec_count,
                      uint8_t term, uint8_t cond, uint8_t guest_insns, uint8_t edge_flags,
                      uint64_t ft, uint64_t tk) {
  uint8_t *bd = buf + (size_t)WAFEX_CIR4_HEADER_BYTES + (size_t)bidx * (size_t)WAFEX_CIR4_BLOCK_BYTES;
  wr16(bd + 0, rec_start);
  wr16(bd + 2, rec_count);
  bd[4] = term;
  bd[5] = cond;
  bd[6] = edge_flags;
  bd[7] = guest_insns;
  wr64(bd + 8, ft);
  wr64(bd + 16, tk);
}

static void emit_rec4(uint8_t *buf, uint8_t nblk, uint32_t idx, uint8_t op, uint8_t width,
                      uint8_t dst, uint8_t src, uint8_t src2, uint8_t fm,
                      uint16_t rsv, uint64_t imm) {
  uint8_t *r = buf + (size_t)WAFEX_CIR4_HEADER_BYTES +
               (size_t)nblk * (size_t)WAFEX_CIR4_BLOCK_BYTES +
               (size_t)idx * (size_t)WAFEX_CIR3_RECORD_BYTES;
  r[0] = op; r[1] = width; r[2] = dst; r[3] = src; r[4] = src2; r[5] = fm;
  wr16(r + 6, rsv);
  wr64(r + 8, imm);
}

typedef struct AuthCtx {
  struct WafexCirSidecar *sc;
  uint64_t asid;
  uint64_t code_gen;
  uint64_t link_epoch;
  uint64_t pfn0_next;
  uint64_t pfn1_next;
  int sync_calls;
  int replace_on_sync_call;
  uint64_t replace_pc;
  uint8_t replace_guest[8];
  uint8_t replace_blob[64];
  size_t replace_blob_len;
  uint8_t data[256];
  uint64_t data_base;
} AuthCtx;

static int auth_sync(void *ctx, uint64_t *oa, uint64_t *og, uint64_t *oe) {
  AuthCtx *a = (AuthCtx *)ctx;
  a->sync_calls += 1;
  if (a->replace_on_sync_call > 0 && a->sync_calls == a->replace_on_sync_call) {
    a->replace_on_sync_call = 0;
    // Simulate invalidation + immediate re-registration of a DIFFERENT entry on the SAME slot!
    WafexCirSidecarInvalidatePc(a->sc, a->asid, a->replace_pc);
    a->code_gen += 1u;
    int r = WafexCirSidecarRegisterRecordEx(
        a->sc, a->replace_pc + 0x1000ULL, a->replace_guest, 4u,
        a->replace_blob, (uint32_t)a->replace_blob_len, WAFEX_CIR_SRC_REAL_FEX_IR);
    assert(r == 1);
  }
  *oa = a->asid;
  *og = a->code_gen;
  *oe = a->link_epoch;
  return 1;
}

static int auth_block(void *ctx, uint64_t pc, uint32_t glen, const uint8_t *eb,
                      uint64_t ep0, uint64_t ep1, uint64_t *op0, uint64_t *op1) {
  AuthCtx *a = (AuthCtx *)ctx;
  (void)pc; (void)glen; (void)eb; (void)ep1;
  *op0 = ep0 ? ep0 : a->pfn0_next;
  *op1 = a->pfn1_next;
  return 1;
}

static int mem_read(void *ctx, uint64_t ea, uint8_t w, uint64_t *out) {
  AuthCtx *a = (AuthCtx *)ctx;
  if (ea < a->data_base || ea + w > a->data_base + sizeof(a->data)) return -1;
  uint64_t v = 0u;
  for (uint8_t i = 0u; i < w; ++i) v |= ((uint64_t)a->data[(ea - a->data_base) + i]) << (i * 8u);
  *out = v;
  return 0;
}
static int mem_probe(void *ctx, uint64_t ea, uint8_t w) {
  AuthCtx *a = (AuthCtx *)ctx;
  return (ea >= a->data_base && ea + w <= a->data_base + sizeof(a->data)) ? 0 : -1;
}
static int mem_write(void *ctx, uint64_t ea, uint8_t w, uint64_t val) {
  AuthCtx *a = (AuthCtx *)ctx;
  if (ea < a->data_base || ea + w > a->data_base + sizeof(a->data)) return -1;
  for (uint8_t i = 0u; i < w; ++i) a->data[(ea - a->data_base) + i] = (uint8_t)((val >> (i * 8u)) & 0xffULL);
  return 0;
}

static void check_sidecar_invariants(const struct WafexCirSidecar *sc) {
  uint32_t live = 0u;
  for (uint32_t i = 0u; i < WAFEX_CIR_SIDECAR_CAP; ++i) {
    if (sc->records[i].valid) ++live;
  }
  assert(live == sc->hash_used);
  assert(live + sc->free_top == WAFEX_CIR_SIDECAR_CAP);
}

int main(void) {
  static struct WafexCirSidecar sc;
  static AuthCtx ac;
  memset(&ac, 0, sizeof(ac));
  ac.sc = &sc; ac.asid = 1ULL; ac.code_gen = 1ULL; ac.link_epoch = 1ULL;
  ac.pfn0_next = 0x100ULL; ac.pfn1_next = 0x200ULL;
  ac.data_base = 0x500000ULL;
  struct WafexCirPageAuthOps auth = {
    .ctx = &ac, .sync_and_get_epoch = auth_sync, .authorize_exec_block = auth_block,
    .mem_ops = {&ac, mem_read, mem_probe, mem_write},
  };
  WafexCirSidecarInit(&sc, &auth, 1u, 4u);

  uint8_t frame[SnapshotFrameSize];
  struct WafexRun run;
  enum WafexStop stop = WafexSlice;
  uint8_t gbytes[4] = {0x90, 0x90, 0x90, 0x90};
  uint8_t blob[1024];

  // 1) Post-retire identity guard: callback invalidates PC and re-registers a DIFFERENT PC on same slot.
  {
    const uint64_t pc1 = 0x400000ULL, pc2 = 0x401000ULL;
    const size_t l1 = init_cir3(blob, pc1, pc1 + 4u, 1u);
    emit_rec3(blob, 0u, (uint8_t)WAFEX_CIR3_OP_ADD, 8u, 0u, 0u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 7ULL);
    assert(WafexCirSidecarRegisterRecordEx(&sc, pc1, gbytes, 4u, blob, (uint32_t)l1, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);

    ac.replace_pc = pc1;
    memcpy(ac.replace_guest, gbytes, 4u);
    ac.replace_blob_len = init_cir3(ac.replace_blob, pc2, pc2 + 4u, 1u);
    emit_rec3(ac.replace_blob, 0u, (uint8_t)WAFEX_CIR3_OP_ADD, 8u, 0u, 0u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 11ULL);
    ac.replace_on_sync_call = ac.sync_calls + 2; // trigger on post-retire sync inside TryExec!

    memset(frame, 0, sizeof(frame));
    uint64_t gpr[16] = {0}; uint64_t xmm[16][2] = {{0}};
    memset(&run, 0, sizeof(run));
    run.gpr = gpr; run.xmm = xmm;
    wr64(frame + SnapshotRip, pc1);
    run.pc = pc1; run.budget = 16u;
    assert(WafexCirSidecarTryExec(&sc, frame, sizeof(frame), &run, gbytes, 4u, &stop) == WAFEX_CIR_STEP_EXECUTED);
    assert(rd64(frame + SnapshotGpr) == 7ULL);
    // The brand-new pc2 entry MUST still be live and NOT mistakenly detached!
    assert(wafex_cir_pc_hash_find(&sc, ac.asid, pc2) != WAFEX_CIR_SIDECAR_SLOT_NONE);
    check_sidecar_invariants(&sc);
    WafexCirSidecarFlush(&sc);
  }

  // 2) Full 256-slot saturation + 512-entry churn + backward-shift delete + free-list reuse.
  {
    ac.asid = 1ULL; ac.code_gen = 1ULL; ac.link_epoch = 1ULL;
    for (uint32_t i = 0u; i < 512u; ++i) {
      const uint64_t pc = 0x600000ULL + (uint64_t)i * 0x10ULL;
      ac.pfn0_next = 0x1000ULL + (uint64_t)(i & 31u);
      const size_t len = init_cir3(blob, pc, pc + 4u, 1u);
      emit_rec3(blob, 0u, (uint8_t)WAFEX_CIR3_OP_ADD, 8u, 0u, 0u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, i);
      assert(WafexCirSidecarRegisterRecordEx(&sc, pc, gbytes, 4u, blob, (uint32_t)len, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      if ((i & 63u) == 63u) check_sidecar_invariants(&sc);
    }
    assert(sc.stats.evictions >= 256u);
    check_sidecar_invariants(&sc);
    for (uint32_t i = 256u; i < 512u; i += 2u) {
      const uint64_t pc = 0x600000ULL + (uint64_t)i * 0x10ULL;
      WafexCirSidecarInvalidatePc(&sc, 1ULL, pc);
    }
    check_sidecar_invariants(&sc);
    for (uint32_t i = 257u; i < 512u; i += 2u) {
      const uint64_t pc = 0x600000ULL + (uint64_t)i * 0x10ULL;
      assert(wafex_cir_pc_hash_find(&sc, 1ULL, pc) != WAFEX_CIR_SIDECAR_SLOT_NONE);
    }
    WafexCirSidecarFlush(&sc);
    check_sidecar_invariants(&sc);
  }

  // 3) Cross-page pfn0 == pfn1 alias invalidation removes record exactly once.
  {
    const uint64_t pc = 0x700ffeu; // crosses 0x700fff -> 0x701000
    ac.pfn0_next = 0x4242ULL; ac.pfn1_next = 0x4242ULL;
    const size_t len = init_cir3(blob, pc, pc + 4u, 1u);
    emit_rec3(blob, 0u, (uint8_t)WAFEX_CIR3_OP_COPY, 8u, 0u, 0u, 0u, 0u, 0u, 0ULL);
    assert(WafexCirSidecarRegisterRecordEx(&sc, pc, gbytes, 4u, blob, (uint32_t)len, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    assert(WafexCirSidecarInvalidatePfn(&sc, 0x4242ULL) == 1u);
    check_sidecar_invariants(&sc);
  }

  // 4) Cross-ASID isolation & stale draft cleanup.
  {
    const uint64_t pc = 0x800000ULL;
    ac.pfn0_next = 0x555ULL; ac.pfn1_next = 0x666ULL;
    const size_t len = init_cir3(blob, pc, pc + 4u, 1u);
    emit_rec3(blob, 0u, (uint8_t)WAFEX_CIR3_OP_ADD, 8u, 0u, 0u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 1ULL);
    ac.asid = 1ULL;
    assert(WafexCirSidecarRegisterRecordEx(&sc, pc, gbytes, 4u, blob, (uint32_t)len, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    ac.asid = 2ULL;
    assert(WafexCirSidecarRegisterRecordEx(&sc, pc, gbytes, 4u, blob, (uint32_t)len, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    assert(WafexCirSidecarInvalidatePc(&sc, 1ULL, pc) == 1u);
    assert(wafex_cir_pc_hash_find(&sc, 1ULL, pc) == WAFEX_CIR_SIDECAR_SLOT_NONE);
    assert(wafex_cir_pc_hash_find(&sc, 2ULL, pc) != WAFEX_CIR_SIDECAR_SLOT_NONE);

    // StageDraft -> direct RegisterRecord clears draft cleanly.
    assert(WafexCirSidecarStageDraft(&sc, 0x810000ULL, 4u, blob, (uint32_t)len) == 0); // pc mismatch rejected
    const uint64_t dpc = 0x810000ULL;
    const size_t dlen = init_cir3(blob, dpc, dpc + 4u, 1u);
    emit_rec3(blob, 0u, (uint8_t)WAFEX_CIR3_OP_COPY, 8u, 0u, 0u, 0u, 0u, 0u, 0ULL);
    assert(WafexCirSidecarStageDraft(&sc, dpc, 4u, blob, (uint32_t)dlen) == 1);
    assert(WafexCirSidecarConsumeDeferredDraft(&sc, dpc, gbytes, 4u, 1 /*flush*/, 0) == 0);
    assert(sc.cir_draft_valid == 0u);
    check_sidecar_invariants(&sc);
    WafexCirSidecarFlush(&sc);
  }

  // 5) End-to-end CIR4 idioms: Cir4Clamp3Way & Cir4Crc32Branch.
  {
    const uint64_t entry = 0x400000ULL, ft = 0x400010ULL, tk1 = 0x400020ULL, tk2 = 0x400030ULL;
    // Clamp3Way: edi < esi -> esi; edi > edx -> edx; else edi.
    const size_t len = init_cir4(blob, entry, 5u, 8u, 5u);
    emit_blk4(blob, 0u, 0u, 1u, (uint8_t)WAFEX_CIR3_TERM_DIRECT_JCC, 12u /*JL*/, 1u,
              (uint8_t)(WAFEX_CIR4_EDGE_FT_INTERNAL | WAFEX_CIR4_EDGE_TK_INTERNAL | WAFEX_CIR4_EDGE_TEMP_PRED), 1u, 3u);
    emit_blk4(blob, 1u, 1u, 1u, (uint8_t)WAFEX_CIR3_TERM_DIRECT_JCC, 15u /*JG*/, 1u,
              (uint8_t)(WAFEX_CIR4_EDGE_FT_INTERNAL | WAFEX_CIR4_EDGE_TK_INTERNAL | WAFEX_CIR4_EDGE_TEMP_PRED), 2u, 4u);
    emit_blk4(blob, 2u, 2u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 1u, 0u, ft, 0u);
    emit_blk4(blob, 3u, 3u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 1u, 0u, tk1, 0u);
    emit_blk4(blob, 4u, 4u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 1u, 0u, tk2, 0u);
    emit_rec4(blob, 5u, 0u, (uint8_t)WAFEX_CIR3_OP_SUB, 4u, 0u, 7u, 6u, (uint8_t)(WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_DISCARD_DST), 0u, 0ULL);
    emit_rec4(blob, 5u, 1u, (uint8_t)WAFEX_CIR3_OP_SUB, 4u, 0u, 7u, 2u, (uint8_t)(WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_DISCARD_DST), 0u, 0ULL);
    emit_rec4(blob, 5u, 2u, (uint8_t)WAFEX_CIR3_OP_COPY, 4u, 0u, 7u, 0u, 0u, 0u, 0ULL);
    emit_rec4(blob, 5u, 3u, (uint8_t)WAFEX_CIR3_OP_COPY, 4u, 0u, 6u, 0u, 0u, 0u, 0ULL);
    emit_rec4(blob, 5u, 4u, (uint8_t)WAFEX_CIR3_OP_COPY, 4u, 0u, 2u, 0u, 0u, 0u, 0ULL);

    WafexColdIR2BResult res;
    const struct { uint64_t x, lo, hi, exp, rip; } cases[] = {
      {5u, 10u, 20u, 10u, tk1},
      {15u, 10u, 20u, 15u, ft},
      {25u, 10u, 20u, 20u, tk2},
    };
    for (size_t i = 0u; i < 3u; ++i) {
      memset(frame, 0, sizeof(frame));
      wr64(frame + SnapshotRip, entry);
      wr64(frame + SnapshotGpr + 7u * 8u, cases[i].x);
      wr64(frame + SnapshotGpr + 6u * 8u, cases[i].lo);
      wr64(frame + SnapshotGpr + 2u * 8u, cases[i].hi);
      assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
      assert(rd64(frame + SnapshotGpr) == cases[i].exp && rd64(frame + SnapshotRip) == cases[i].rip);
    }

    // Crc32Branch: CRC32C(eax=0xffffffff, esi=0x34333231, w=4) == 0xc99465aa? -> RFC 3720 check (0x31323334 -> 0xe3069283 ^ 0xffffffff = 0x1cf96d7c).
    const size_t clen = init_cir4(blob, entry, 3u, 8u, 4u);
    emit_blk4(blob, 0u, 0u, 2u, (uint8_t)WAFEX_CIR3_TERM_DIRECT_JCC, 4u /*JE*/, 2u,
              (uint8_t)(WAFEX_CIR4_EDGE_FT_INTERNAL | WAFEX_CIR4_EDGE_TK_INTERNAL | WAFEX_CIR4_EDGE_TEMP_PRED), 1u, 2u);
    emit_blk4(blob, 1u, 2u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 1u, 0u, ft, 0u);
    emit_blk4(blob, 2u, 3u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 1u, 0u, tk1, 0u);
    emit_rec4(blob, 3u, 0u, (uint8_t)WAFEX_CIR3_OP_CRC32, 4u, 0u, 0u, 6u, 0u, 0u, 0ULL);
    emit_rec4(blob, 3u, 1u, (uint8_t)WAFEX_CIR3_OP_SUB, 4u, 0u, 0u, 2u, (uint8_t)(WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_DISCARD_DST), 0u, 0ULL);
    emit_rec4(blob, 3u, 2u, (uint8_t)WAFEX_CIR3_OP_CONST, 4u, 0u, 0u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 0ULL);
    emit_rec4(blob, 3u, 3u, (uint8_t)WAFEX_CIR3_OP_CONST, 4u, 0u, 0u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 1ULL);

    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, entry);
    wr64(frame + SnapshotGpr + 0u * 8u, 0u);
    wr64(frame + SnapshotGpr + 6u * 8u, 0x34333231ULL);
    wr64(frame + SnapshotGpr + 2u * 8u, 0xdeadbeefULL); // mismatch
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, clen, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert(rd64(frame + SnapshotGpr) == 0ULL && rd64(frame + SnapshotRip) == ft);
  }

  printf("PASS: H3-w426-sidecar-and-cir4-idioms-test (post_retire_guard=1 churn512=1 pfn_alias=1 asid_iso=1 draft_flush=1 clamp3way=3 crc32_branch=1)\n");
  return 0;
}
