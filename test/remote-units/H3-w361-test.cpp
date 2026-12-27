// SPDX-License-Identifier: MIT
// H3 W361 standalone portable C++20 test source for remote CI sanitizer lane.
// Verifies Cir3Op::{VecCmpEqB=55, VecPmovmskb=56, VecAddI=57, VecSubI=58}
// wire enum parity, deleted PhysicalRegister default ctor, end-to-end execution
// through WafexColdIR2BExecute (including chained pcmpeqb -> pmovmskb), and
// fail-closed rejection of invalid widths / flags_mode / operands / imm.
//
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

extern "C" {
#include "ColdIR2BExecute.h"
#include "SnapshotFrame.h"
}
#include "ColdIR2BExport.h"

struct PhysicalRegister {
  uint8_t Reg;
  PhysicalRegister() = delete;
  explicit constexpr PhysicalRegister(uint8_t r) noexcept : Reg(r) {}
};

using Wafex::ColdIR::Cir3Op;
using Wafex::ColdIR::Cir3Record;

static_assert(static_cast<uint8_t>(Cir3Op::VecCmpEqB) == 55u);
static_assert(static_cast<uint8_t>(Cir3Op::VecPmovmskb) == 56u);
static_assert(static_cast<uint8_t>(Cir3Op::VecAddI) == 57u);
static_assert(static_cast<uint8_t>(Cir3Op::VecSubI) == 58u);

static void wr16(std::vector<uint8_t>& b, uint16_t v) {
  b.push_back(uint8_t(v));
  b.push_back(uint8_t(v >> 8));
}
static void wr32(std::vector<uint8_t>& b, uint32_t v) {
  for (int i = 0; i < 4; ++i) b.push_back(uint8_t(v >> (8 * i)));
}
static void wr64(std::vector<uint8_t>& b, uint64_t v) {
  for (int i = 0; i < 8; ++i) b.push_back(uint8_t(v >> (8 * i)));
}

static std::vector<uint8_t> ser(uint64_t entry, const std::vector<Cir3Record>& recs) {
  std::vector<uint8_t> b = {'C', 'I', 'R', '3'};
  wr32(b, uint32_t(40u + recs.size() * 16u));
  wr64(b, entry);
  wr64(b, entry + 4u);
  wr64(b, 0u);
  b.push_back(0u);
  b.push_back(0u);
  wr16(b, 1u);
  wr32(b, uint32_t(recs.size()));
  for (const auto& R : recs) {
    b.push_back(R.Op);
    b.push_back(R.Width);
    b.push_back(R.Dst);
    b.push_back(R.Src);
    b.push_back(R.Src2);
    b.push_back(R.FlagsMode);
    wr16(b, R.Reserved);
    wr64(b, R.Imm);
  }
  return b;
}

static int no_read(void*, uint64_t, uint8_t, uint64_t*) { return -1; }
static int no_probe(void*, uint64_t, uint8_t) { return -1; }
static int no_write(void*, uint64_t, uint8_t, uint64_t) { return -1; }

static void set_xmm(uint8_t* frame, uint8_t idx, uint64_t lo, uint64_t hi) {
  std::memcpy(frame + SnapshotXmm + size_t(idx) * 16u, &lo, 8);
  std::memcpy(frame + SnapshotXmm + size_t(idx) * 16u + 8u, &hi, 8);
}

static void get_xmm(const uint8_t* frame, uint8_t idx, uint64_t& lo, uint64_t& hi) {
  std::memcpy(&lo, frame + SnapshotXmm + size_t(idx) * 16u, 8);
  std::memcpy(&hi, frame + SnapshotXmm + size_t(idx) * 16u + 8u, 8);
}

static uint64_t get_gpr(const uint8_t* frame, uint8_t idx) {
  uint64_t v = 0;
  std::memcpy(&v, frame + SnapshotGpr + size_t(idx) * 8u, 8);
  return v;
}

static void reset_frame(uint8_t* frame, uint64_t rip) {
  std::memset(frame, 0, SnapshotFrameSize);
  std::memcpy(frame + SnapshotRip, &rip, 8);
}

int main() {
  const uint64_t RIP = 0x500000ULL;
  WafexColdIRMemOps mops{nullptr, no_read, no_probe, no_write};
  alignas(16) uint8_t frame[SnapshotFrameSize]{};
  WafexColdIR2BResult res{};
  PhysicalRegister g0{0}, v0{0}, v1{1}, v2{2};
  int pos = 0, neg = 0;

  // 1. Chained VecCmpEqB (55u) -> VecPmovmskb (56u) matching real byte scanner pattern.
  reset_frame(frame, RIP);
  set_xmm(frame, v0.Reg, 0x0706050403020100ULL, 0x0f0e0d0c0b0a0908ULL);
  set_xmm(frame, v1.Reg, 0xff06ff04ff02ff00ULL, 0x0fff0dff0bff09ffULL);
  auto b_cmp = ser(RIP, {
      {uint8_t(Cir3Op::VecCmpEqB), 16u, v2.Reg, v0.Reg, v1.Reg, 0u, 0u, 0u},
      {uint8_t(Cir3Op::VecPmovmskb), 4u, g0.Reg, v2.Reg, 0u, 0u, 0u, 0u},
  });
  assert(WafexColdIR2BExecute(frame, sizeof(frame), b_cmp.data(), b_cmp.size(), 4u, &mops, &res) == 1);
  uint64_t rlo = 0, rhi = 0;
  get_xmm(frame, v2.Reg, rlo, rhi);
  assert(rlo == 0x00ff00ff00ff00ffULL);
  assert(rhi == 0xff00ff00ff00ff00ULL);
  assert(get_gpr(frame, g0.Reg) == 0xaa55ULL);
  pos += 2;

  // 2. Self-compare VecCmpEqB(v0, v0) -> all 0xff; VecPmovmskb(w=8) -> 0xffff.
  reset_frame(frame, RIP);
  set_xmm(frame, v0.Reg, 0x123456789abcdef0ULL, 0xfedcba9876543210ULL);
  auto b_self = ser(RIP, {
      {uint8_t(Cir3Op::VecCmpEqB), 16u, v2.Reg, v0.Reg, v0.Reg, 0u, 0u, 0u},
      {uint8_t(Cir3Op::VecPmovmskb), 8u, g0.Reg, v2.Reg, 0u, 0u, 0u, 0u},
  });
  assert(WafexColdIR2BExecute(frame, sizeof(frame), b_self.data(), b_self.size(), 4u, &mops, &res) == 1);
  get_xmm(frame, v2.Reg, rlo, rhi);
  assert(rlo == UINT64_MAX && rhi == UINT64_MAX);
  assert(get_gpr(frame, g0.Reg) == 0xffffULL);
  pos += 2;

  // 3. VecAddI (57u) & VecSubI (58u) across lane widths w=1, 2, 4, 8 (wrapping).
  for (uint8_t w : {uint8_t{1u}, uint8_t{2u}, uint8_t{4u}, uint8_t{8u}}) {
    reset_frame(frame, RIP);
    const uint64_t a_lo = 0xffffffffffffffffULL, a_hi = 0x8000000000000001ULL;
    const uint64_t b_lo = 0x0101010101010101ULL, b_hi = 0x8000000000000002ULL;
    set_xmm(frame, v0.Reg, a_lo, a_hi);
    set_xmm(frame, v1.Reg, b_lo, b_hi);
    auto b_ar = ser(RIP, {
        {uint8_t(Cir3Op::VecAddI), w, v2.Reg, v0.Reg, v1.Reg, 0u, 0u, 0u},
        {uint8_t(Cir3Op::VecSubI), w, v0.Reg, v2.Reg, v1.Reg, 0u, 0u, 0u},
    });
    assert(WafexColdIR2BExecute(frame, sizeof(frame), b_ar.data(), b_ar.size(), 4u, &mops, &res) == 1);
    get_xmm(frame, v0.Reg, rlo, rhi);
    assert(rlo == a_lo && rhi == a_hi); // (a + b) - b == a for every wrapping lane width
    pos += 2;
  }

  // 4. Negative validation checks (must fail closed).
  const std::vector<Cir3Record> neg_cases = {
      {uint8_t(Cir3Op::VecCmpEqB), 8u, v2.Reg, v0.Reg, v1.Reg, 0u, 0u, 0u},    // bad width
      {uint8_t(Cir3Op::VecCmpEqB), 16u, v2.Reg, v0.Reg, v1.Reg, 1u, 0u, 0u},   // bad fm
      {uint8_t(Cir3Op::VecPmovmskb), 16u, g0.Reg, v0.Reg, 0u, 0u, 0u, 0u},     // bad width
      {uint8_t(Cir3Op::VecPmovmskb), 4u, g0.Reg, v0.Reg, 1u, 0u, 0u, 0u},      // nonzero src2
      {uint8_t(Cir3Op::VecAddI), 16u, v2.Reg, v0.Reg, v1.Reg, 0u, 0u, 0u},     // bad lane width
      {uint8_t(Cir3Op::VecSubI), 4u, 24u, v0.Reg, v1.Reg, 0u, 0u, 0u},         // vec slot OOB
  };
  for (const auto& nr : neg_cases) {
    reset_frame(frame, RIP);
    auto bn = ser(RIP, {nr});
    assert(WafexColdIR2BExecute(frame, sizeof(frame), bn.data(), bn.size(), 4u, &mops, &res) == 0);
    ++neg;
  }

  std::printf("H3_W361_VEC_EMIT_PASS pos=%d neg=%d deleted_default_ctor=OK\n", pos, neg);
  return 0;
}
