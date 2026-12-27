// SPDX-License-Identifier: MIT
// H3 W436: verify CIR3 wire sequences emitted for fused read-only scalar ops
// (OP_WASMMADD, OP_WASMADDRSCALEADD, OP_WASMROTXOR, OP_WASMABS) on both w=4 and w=8,
// including INT_MIN wrapping, Dst==Src aliasing, and zero architectural flag mutation.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cir/ColdIR2BExecute.h"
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

static void enc(uint8_t *r, uint8_t op, uint8_t w, uint8_t dst,
                uint8_t src, uint8_t src2, uint8_t fm, uint64_t imm) {
  memset(r, 0, WAFEX_CIR3_RECORD_BYTES);
  r[0] = op; r[1] = w; r[2] = dst; r[3] = src; r[4] = src2; r[5] = fm;
  wr64(r + 8, imm);
}

static uint32_t build(uint8_t *buf, uint64_t entry, uint32_t nrecs, const uint8_t *recs) {
  const uint32_t total = WAFEX_CIR3_HEADER_BYTES + nrecs * WAFEX_CIR3_RECORD_BYTES;
  memset(buf, 0, total);
  buf[0] = 'C'; buf[1] = 'I'; buf[2] = 'R'; buf[3] = '3';
  wr32(buf + 4, total);
  wr64(buf + 8, entry);
  wr64(buf + 16, entry + 4u);
  buf[32] = WAFEX_CIR3_TERM_STRAIGHTLINE;
  buf[34] = 1u;
  wr32(buf + 36, nrecs);
  memcpy(buf + WAFEX_CIR3_HEADER_BYTES, recs, nrecs * WAFEX_CIR3_RECORD_BYTES);
  return total;
}

static void seed_flags(uint8_t *frame, uint64_t entry) {
  memset(frame, 0, SnapshotFrameSize);
  wr64(frame + SnapshotRip, entry);
  frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = 0xb5u;
  wr32(frame + SnapshotParity, 0x3cu);
  wr32(frame + SnapshotAux, 0x10u);
  frame[SnapshotFlags + 10] = 0xffu;
}

static void check_flags_untouched(const uint8_t *frame) {
  assert(frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] == 0xb5u);
  assert(rd32(frame + SnapshotParity) == 0x3cu);
  assert(rd32(frame + SnapshotAux) == 0x10u);
  assert(frame[SnapshotFlags + 10] == 0xffu);
}

int main(void) {
  const uint64_t entry = 0x401000ULL;
  uint8_t frame[SnapshotFrameSize], recs[64], blob[256];
  WafexColdIR2BResult res = {0};

  // 1. WasmMAdd i64 (Subtract=0): r0 = r1*r2 + r0 (aliasing dst==addend)
  seed_flags(frame, entry);
  wr64(frame + SnapshotGpr + 0 * 8, 100ULL);
  wr64(frame + SnapshotGpr + 1 * 8, 7ULL);
  wr64(frame + SnapshotGpr + 2 * 8, 9ULL);
  enc(recs + 0, WAFEX_CIR3_OP_MUL, 8u, 62u, 1u, 2u, 0u, 0u);
  enc(recs + 16, WAFEX_CIR3_OP_ADD, 8u, 0u, 62u, 0u, 0u, 0u);
  uint32_t blen = build(blob, entry, 2u, recs);
  assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, blen, 4u, NULL, &res) == 1);
  assert(res.status == WAFEX_CIR3_OK && rd64(frame + SnapshotGpr) == 163ULL);
  check_flags_untouched(frame);

  // 2. WasmMAdd i32 (Subtract=1): r0 = zext32(r0 - r1*r2)
  seed_flags(frame, entry);
  wr64(frame + SnapshotGpr + 0 * 8, 0xffffffff00000010ULL);
  wr64(frame + SnapshotGpr + 1 * 8, 5ULL);
  wr64(frame + SnapshotGpr + 2 * 8, 4ULL);
  enc(recs + 0, WAFEX_CIR3_OP_MUL, 4u, 62u, 1u, 2u, 0u, 0u);
  enc(recs + 16, WAFEX_CIR3_OP_SUB, 4u, 0u, 0u, 62u, 0u, 0u);
  blen = build(blob, entry, 2u, recs);
  assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, blen, 4u, NULL, &res) == 1);
  assert(res.status == WAFEX_CIR3_OK && rd64(frame + SnapshotGpr) == 0xfffffffcULL);
  check_flags_untouched(frame);

  // 3. WasmAddrScaleAdd i64 (Shift=3, Disp=-16): r0 = r0 + (r0 << 3) - 16
  seed_flags(frame, entry);
  wr64(frame + SnapshotGpr + 0 * 8, 10ULL);
  enc(recs + 0, WAFEX_CIR3_OP_SHL, 8u, 62u, 0u, 0u, WAFEX_CIR3_FM_IMM_MODE, 3ULL);
  enc(recs + 16, WAFEX_CIR3_OP_ADD, 8u, 0u, 0u, 62u, 0u, 0u);
  enc(recs + 32, WAFEX_CIR3_OP_ADD, 8u, 0u, 0u, 0u, WAFEX_CIR3_FM_IMM_MODE, (uint64_t)(int64_t)-16);
  blen = build(blob, entry, 3u, recs);
  assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, blen, 4u, NULL, &res) == 1);
  assert(res.status == WAFEX_CIR3_OK && rd64(frame + SnapshotGpr) == 74ULL);
  check_flags_untouched(frame);

  // 4. WasmRotXor i32 (Rot=13): r0 = zext32(r1 ^ rotr32(r2, 13))
  const uint32_t v1 = 0x12345678u, v2 = 0x9abcdef0u;
  const uint32_t want = v1 ^ ((v2 >> 13u) | (v2 << 19u));
  seed_flags(frame, entry);
  wr64(frame + SnapshotGpr + 1 * 8, 0xdead000000000000ULL | v1);
  wr64(frame + SnapshotGpr + 2 * 8, 0xbeef000000000000ULL | v2);
  enc(recs + 0, WAFEX_CIR3_OP_ROR, 4u, 62u, 2u, 0u, WAFEX_CIR3_FM_IMM_MODE, 13ULL);
  enc(recs + 16, WAFEX_CIR3_OP_XOR, 4u, 0u, 1u, 62u, 0u, 0u);
  blen = build(blob, entry, 2u, recs);
  assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, blen, 4u, NULL, &res) == 1);
  assert(res.status == WAFEX_CIR3_OK && rd64(frame + SnapshotGpr) == (uint64_t)want);
  check_flags_untouched(frame);

  // 5. WasmAbs i64 (-42, INT64_MIN) & i32 (INT32_MIN)
  enc(recs + 0, WAFEX_CIR3_OP_SAR, 8u, 62u, 0u, 0u, WAFEX_CIR3_FM_IMM_MODE, 63ULL);
  enc(recs + 16, WAFEX_CIR3_OP_XOR, 8u, 63u, 0u, 62u, 0u, 0u);
  enc(recs + 32, WAFEX_CIR3_OP_SUB, 8u, 0u, 63u, 62u, 0u, 0u);
  blen = build(blob, entry, 3u, recs);
  seed_flags(frame, entry);
  wr64(frame + SnapshotGpr, (uint64_t)-42LL);
  assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, blen, 4u, NULL, &res) == 1);
  assert(res.status == WAFEX_CIR3_OK && rd64(frame + SnapshotGpr) == 42ULL);
  check_flags_untouched(frame);

  seed_flags(frame, entry);
  wr64(frame + SnapshotGpr, 0x8000000000000000ULL);
  assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, blen, 4u, NULL, &res) == 1);
  assert(res.status == WAFEX_CIR3_OK && rd64(frame + SnapshotGpr) == 0x8000000000000000ULL);
  check_flags_untouched(frame);

  enc(recs + 0, WAFEX_CIR3_OP_SAR, 4u, 62u, 0u, 0u, WAFEX_CIR3_FM_IMM_MODE, 31ULL);
  enc(recs + 16, WAFEX_CIR3_OP_XOR, 4u, 63u, 0u, 62u, 0u, 0u);
  enc(recs + 32, WAFEX_CIR3_OP_SUB, 4u, 0u, 63u, 62u, 0u, 0u);
  blen = build(blob, entry, 3u, recs);
  seed_flags(frame, entry);
  wr64(frame + SnapshotGpr, 0xffffffff80000000ULL);
  assert(WafexColdIR2BExecute(frame, sizeof(frame), blob, blen, 4u, NULL, &res) == 1);
  assert(res.status == WAFEX_CIR3_OK && rd64(frame + SnapshotGpr) == 0x80000000ULL);
  check_flags_untouched(frame);

  printf("PASS H3-w436-cir-fused-readonly-test\n");
  return 0;
}
