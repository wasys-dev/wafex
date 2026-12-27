// SPDX-License-Identifier: MIT
#include "VectorFillBurst.h"
#include <cstdio>
using namespace FEXCore::CPU::Wasm64;
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "FAIL W372 line %d: %s\n", __LINE__, #c); return 1; } ++checks; } while (0)
int main() {
  int checks = 0;
  constexpr uint64_t PG = 0x10000ULL;
  constexpr uint64_t TAG = (1ULL << 32) | 1ULL;
  constexpr uint64_t WO_EP = (1ULL << 32) | 2ULL;
  constexpr uint64_t RW_EP = (1ULL << 32) | 3ULL;
  constexpr uint64_t RO_EP = (1ULL << 32) | 1ULL;
  constexpr uint64_t STALE_EP = (2ULL << 32) | 2ULL;

  VectorFillBurstPlan p {};
  p.NumOps = 4; p.StrideBytes = 64; p.InsnsPerIter = 6;
  p.DstBaseLocal = 2; p.CtrlLocal = 3; p.DstBaseOffset = 16;
  p.Stores = {{{0, 10}, {16, 10}, {32, 10}, {48, 10}}};
  CHECK(ValidateVectorFillBurstPlan(p));
  p.DstBaseOffset = 129; CHECK(!ValidateVectorFillBurstPlan(p));
  p.DstBaseOffset = -129; CHECK(!ValidateVectorFillBurstPlan(p));
  p.DstBaseOffset = -16; CHECK(ValidateVectorFillBurstPlan(p));
  p.HasLoadOrCallOrBranch = true; CHECK(!ValidateVectorFillBurstPlan(p));
  p.HasLoadOrCallOrBranch = false;

  // Positive: DstVA+16 == PG+0x100, RemBytes=256 (4 iters -> MaxIters-1 = 3)
  CHECK(ComputeVectorFillBurstIters(PG + 0x0f0, 256, 1000, 64, 6, PG, WO_EP, TAG, true, true, 16) == 3ULL);
  CHECK(ComputeVectorFillBurstIters(PG + 0x0f0, 256, 1000, 64, 6, PG, RW_EP, TAG, true, true, 16) == 3ULL);
  // Negative: RO (Perms=1) and stale epoch rejected
  CHECK(ComputeVectorFillBurstIters(PG + 0x0f0, 256, 1000, 64, 6, PG, RO_EP, TAG, true, true, 16) == 0ULL);
  CHECK(ComputeVectorFillBurstIters(PG + 0x0f0, 256, 1000, 64, 6, PG, STALE_EP, TAG, true, true, 16) == 0ULL);
  // Positive: py_xmm_fill_0x1a98d8 shape (+8 offset aligns PG+0x108 -> PG+0x110)
  CHECK(ComputeVectorFillBurstIters(PG + 0x108, 256, 1000, 64, 6, PG, WO_EP, TAG, true, true, 8) == 3ULL);
  // Negative: unaligned effective address PG+0x108 fails #GP-before-#PF alignment check
  CHECK(ComputeVectorFillBurstIters(PG + 0x100, 256, 1000, 64, 6, PG, WO_EP, TAG, true, true, 8) == 0ULL);
  // Negative: cross-page effective address PG+0xff0 + 64
  CHECK(ComputeVectorFillBurstIters(PG + 0xfe0, 256, 1000, 64, 6, PG, WO_EP, TAG, true, true, 16) == 0ULL);
  // Negative: missing/unaligned guest page
  CHECK(ComputeVectorFillBurstIters(PG + 0x100, 256, 1000, 64, 6, 0, WO_EP, TAG, true, true, 16) == 0ULL);
  // Negative: negative offset underflow below page 0
  CHECK(ComputeVectorFillBurstIters(0x008ULL, 256, 1000, 64, 6, 0x1000ULL, WO_EP, TAG, false, true, -16) == 0ULL);

  std::printf("Z2_W372_PORTABLE_PASS checks=%d\n", checks);
  return 0;
}
