// SPDX-License-Identifier: MIT
// H3 W434 CIR3/CIR4 soundness audit regression tests:
//  1. Architectural AF preservation across WRITE_PF on AND/OR/XOR/SHL/SHR/SAR/SHIFT_NZCV
//  2. WafexCirProviderEmitBlock XOR r32,r32 clears stale AF=1 -> AF=0
//  3. Pre-mutation rollback atomicity on CheckAlign, DivRem (#DE / INT64_MIN/-1), and read-only mem_ops
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cir/ColdIR2BExecute.h"
#include "cir/WafexCirProvider.h"
#include "SnapshotFrame.h"

static void wr32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)((v >> 8) & 0xffu);
  p[2] = (uint8_t)((v >> 16) & 0xffu);
  p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void wr64(uint8_t *p, uint64_t v) {
  wr32(p, (uint32_t)(v & 0xffffffffULL));
  wr32(p + 4, (uint32_t)(v >> 32));
}

static uint32_t rd32(const uint8_t *p) {
  return ((uint32_t)p[0]) | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p) {
  return ((uint64_t)rd32(p)) | ((uint64_t)rd32(p + 4) << 32);
}

static uint32_t build_cir3(uint8_t *buf, uint64_t entry, uint64_t ft,
                           uint32_t insns, uint32_t nrecs, const uint8_t *recs) {
  const uint32_t total = WAFEX_CIR3_HEADER_BYTES + nrecs * WAFEX_CIR3_RECORD_BYTES;
  memset(buf, 0, total);
  buf[0] = 'C'; buf[1] = 'I'; buf[2] = 'R'; buf[3] = '3';
  wr32(buf + 4, total);
  wr64(buf + 8, entry);
  wr64(buf + 16, ft);
  buf[32] = WAFEX_CIR3_TERM_STRAIGHTLINE;
  buf[34] = (uint8_t)insns;
  wr32(buf + 36, nrecs);
  if (nrecs) memcpy(buf + WAFEX_CIR3_HEADER_BYTES, recs, nrecs * WAFEX_CIR3_RECORD_BYTES);
  return total;
}

static void enc_rec(uint8_t *r, uint8_t op, uint8_t w, uint8_t dst,
                    uint8_t src, uint8_t src2, uint8_t fm, uint16_t rsv, uint64_t imm) {
  memset(r, 0, WAFEX_CIR3_RECORD_BYTES);
  r[0] = op; r[1] = w; r[2] = dst; r[3] = src; r[4] = src2; r[5] = fm;
  r[6] = (uint8_t)(rsv & 0xffu); r[7] = (uint8_t)(rsv >> 8);
  wr64(r + 8, imm);
}

static uint32_t get_af(const uint8_t *frame) {
  const uint32_t pf = rd32(frame + SnapshotParity) & 0xffu;
  const uint32_t af = rd32(frame + SnapshotAux);
  return ((pf ^ af) >> 4) & 1u;
}

static void init_frame_with_af(uint8_t *frame, uint64_t rip, uint32_t af_bit, uint32_t pf_raw_init) {
  memset(frame, 0, SnapshotFrameSize);
  wr64(frame + SnapshotRip, rip);
  wr32(frame + SnapshotParity, pf_raw_init);
  wr32(frame + SnapshotAux, (pf_raw_init ^ (af_bit ? 0x10u : 0x00u)) & 0x10u);
  frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = 0x40u; // ZF=1
}

static void test_af_preserved_on_write_pf(void) {
  const uint64_t entry = 0x401000ULL;
  struct Case {
    uint8_t op;
    uint8_t fm;
    uint64_t a;
    uint64_t b;
    uint64_t pf_init;
    uint32_t af_init;
  } cases[] = {
    // Bit 4 flips 0x10 -> 0x00 for both AF=0 and AF=1:
    {WAFEX_CIR3_OP_AND, WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_WRITE_PF, 0x10ULL, 0x0fULL, 0x10u, 1u},
    {WAFEX_CIR3_OP_AND, WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_WRITE_PF, 0x10ULL, 0x0fULL, 0x10u, 0u},
    {WAFEX_CIR3_OP_OR,  WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_WRITE_PF, 0x01ULL, 0x02ULL, 0x10u, 1u},
    {WAFEX_CIR3_OP_XOR, WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_WRITE_PF, 0x11ULL, 0x10ULL, 0x10u, 1u},
    {WAFEX_CIR3_OP_SHL, WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_WRITE_PF | WAFEX_CIR3_FM_IMM_MODE, 0x01ULL, 1ULL, 0x10u, 1u},
    {WAFEX_CIR3_OP_SHR, WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_WRITE_PF | WAFEX_CIR3_FM_IMM_MODE, 0x10ULL, 4ULL, 0x10u, 1u},
    {WAFEX_CIR3_OP_SAR, WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_WRITE_PF | WAFEX_CIR3_FM_IMM_MODE, 0x10ULL, 4ULL, 0x10u, 1u},
    // Bit 4 flips 0x00 -> 0x10 for AF=0:
    {WAFEX_CIR3_OP_OR,  WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_WRITE_PF, 0x10ULL, 0x00ULL, 0x00u, 0u},
    {WAFEX_CIR3_OP_SHL, WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_WRITE_PF | WAFEX_CIR3_FM_IMM_MODE, 0x08ULL, 1ULL, 0x00u, 1u},
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
    uint8_t frame[SnapshotFrameSize];
    init_frame_with_af(frame, entry, cases[i].af_init, (uint32_t)cases[i].pf_init);
    wr64(frame + SnapshotGpr + 0 * 8, cases[i].a);
    wr64(frame + SnapshotGpr + 1 * 8, cases[i].b);
    uint8_t rec[16];
    if (cases[i].fm & WAFEX_CIR3_FM_IMM_MODE) {
      enc_rec(rec, cases[i].op, 8u, 2u, 0u, 0u, cases[i].fm, 0u, cases[i].b);
    } else {
      enc_rec(rec, cases[i].op, 8u, 2u, 0u, 1u, cases[i].fm, 0u, 0u);
    }
    uint8_t blob[128];
    const uint32_t blen = build_cir3(blob, entry, entry + 4, 1u, 1u, rec);
    WafexColdIR2BResult res = {0};
    assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, blen, 4u, NULL, &res) == 1);
    assert(res.status == WAFEX_CIR3_OK);
    assert(get_af(frame) == cases[i].af_init);
  }

  // OP_SHIFT_NZCV (26u) with WRITE_PF (0x04) and res bit4 flipping 0x10 -> 0x00:
  uint8_t frame[SnapshotFrameSize];
  init_frame_with_af(frame, entry, 1u, 0x10u);
  wr64(frame + SnapshotGpr + 0 * 8, 0x10ULL);
  uint8_t rec[16];
  enc_rec(rec, WAFEX_CIR3_OP_SHIFT_NZCV, 8u, 2u, 0u, 0u,
          WAFEX_CIR3_FM_IMM_MODE | WAFEX_CIR3_FM_WRITE_PF | 0x20u /* LSR */, 0u, 4ULL);
  uint8_t blob[128];
  const uint32_t blen = build_cir3(blob, entry, entry + 4, 1u, 1u, rec);
  WafexColdIR2BResult res = {0};
  assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, blen, 4u, NULL, &res) == 1);
  assert(res.status == WAFEX_CIR3_OK);
  assert(rd64(frame + SnapshotGpr + 2 * 8) == 1ULL);
  assert(get_af(frame) == 1u);
}

static void test_provider_xor_clears_af(void) {
  const uint64_t entry = 0x402000ULL;
  const uint8_t code[2] = {0x31u, 0xc0u}; // xor eax, eax
  uint8_t cir3[256];
  uint32_t gi = 0, gb = 0;
  const uint32_t clen = WafexCirProviderEmitBlock(entry, code, sizeof(code), 8u, cir3, sizeof(cir3), &gi, &gb);
  assert(clen >= WAFEX_CIR3_HEADER_BYTES && gi == 1u && gb == 2u);
  uint8_t frame[SnapshotFrameSize];
  init_frame_with_af(frame, entry, 1u, 0x10u); // stale AF=1
  wr64(frame + SnapshotGpr, 0xdeadbeefcafebabeULL);
  WafexColdIR2BResult res = {0};
  assert(WafexColdIR2BExecute(frame, sizeof(frame), cir3, clen, 8u, NULL, &res) == 1);
  assert(res.status == WAFEX_CIR3_OK);
  assert(rd64(frame + SnapshotGpr) == 0ULL);
  assert(get_af(frame) == 0u);
  // NZCV: N=0, Z=1, !C=1 (CF=0), V=0 -> 0x60
  assert(frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] == 0x60u);
}

struct MockMem {
  uint8_t data[64];
  int writes;
};
static int mock_read(void *ctx, uint64_t addr, uint8_t w, uint64_t *out) {
  struct MockMem *m = (struct MockMem *)ctx;
  if (addr < 0x10000ULL || addr + w > 0x10040ULL) return -1;
  uint64_t v = 0;
  memcpy(&v, m->data + (addr - 0x10000ULL), w);
  *out = v;
  return 0;
}
static int mock_probe(void *ctx, uint64_t addr, uint8_t w) {
  (void)ctx;
  if (addr < 0x10000ULL || addr + w > 0x10040ULL) return -1;
  return 0;
}
static int mock_write(void *ctx, uint64_t addr, uint8_t w, uint64_t val) {
  struct MockMem *m = (struct MockMem *)ctx;
  if (addr < 0x10000ULL || addr + w > 0x10040ULL) return -1;
  memcpy(m->data + (addr - 0x10000ULL), &val, w);
  ++m->writes;
  return 0;
}

static void test_premutation_rollback_and_ro_mode(void) {
  const uint64_t entry = 0x403000ULL;
  struct MockMem mm = {0};
  WafexColdIRMemOps rw_ops = {&mm, mock_read, mock_probe, mock_write};
  WafexColdIRMemOps ro_ops = {&mm, mock_read, NULL, NULL};

  // Store followed by misaligned CheckAlign -> zero writes, zero frame mutation.
  uint8_t frame[SnapshotFrameSize], snap[SnapshotFrameSize];
  init_frame_with_af(frame, entry, 1u, 0x10u);
  wr64(frame + SnapshotGpr + 0 * 8, 0x10008ULL);
  wr64(frame + SnapshotGpr + 1 * 8, 0x12345678ULL);
  memcpy(snap, frame, sizeof(frame));
  uint8_t recs[32];
  enc_rec(recs, WAFEX_CIR3_OP_STORE, 8u, 0u, 0u, 1u, 0u, 0u, 0u);
  enc_rec(recs + 16, WAFEX_CIR3_OP_CHECK_ALIGN, 8u, 0u, 0u, 0u, 0u, 0u, 16ULL);
  uint8_t blob[160];
  uint32_t blen = build_cir3(blob, entry, entry + 8, 2u, 2u, recs);
  WafexColdIR2BResult res = {0};
  assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, blen, 8u, &rw_ops, &res) == 0);
  assert(res.status == WAFEX_CIR3_ERR_MEM_PROBE_FAULT && res.committed_store == 0u);
  assert(mm.writes == 0 && memcmp(frame, snap, sizeof(frame)) == 0);

  // Store followed by signed INT64_MIN / -1 DIV_REM fault -> zero writes, zero mutation.
  wr64(frame + SnapshotGpr + 2 * 8, 0x8000000000000000ULL);
  wr64(frame + SnapshotGpr + 3 * 8, 0xffffffffffffffffULL);
  memcpy(snap, frame, sizeof(frame));
  enc_rec(recs + 16, WAFEX_CIR3_OP_DIV_REM, 8u, 4u, 2u, 3u, 0x20u /* SIGNED */, 0u, 0u);
  blen = build_cir3(blob, entry, entry + 8, 2u, 2u, recs);
  assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, blen, 8u, &rw_ops, &res) == 0);
  assert(res.status == WAFEX_CIR3_ERR_DIV_FAULT && res.committed_store == 0u);
  assert(mm.writes == 0 && memcmp(frame, snap, sizeof(frame)) == 0);

  // Read-only Linux mode (probe_write==NULL, write==NULL) rejects store cleanly.
  assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, blen, 8u, &ro_ops, &res) == 0);
  assert(res.status == WAFEX_CIR3_ERR_NO_MEM_OPS && res.committed_store == 0u);
  assert(mm.writes == 0 && memcmp(frame, snap, sizeof(frame)) == 0);
}

int main(void) {
  test_af_preserved_on_write_pf();
  test_provider_xor_clears_af();
  test_premutation_rollback_and_ro_mode();
  printf("PASS H3-w434-cir-soundness-audit-test\n");
  return 0;
}
