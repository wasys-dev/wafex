// SPDX-License-Identifier: MIT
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
using Wafex::ColdIR::kCir3FlagImmMode;
static void wr16(std::vector<uint8_t>& b, uint16_t v) { b.push_back(uint8_t(v)); b.push_back(uint8_t(v >> 8)); }
static void wr32(std::vector<uint8_t>& b, uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(uint8_t(v >> (8 * i))); }
static void wr64(std::vector<uint8_t>& b, uint64_t v) { for (int i = 0; i < 8; ++i) b.push_back(uint8_t(v >> (8 * i))); }
static std::vector<uint8_t> ser(uint64_t e, const std::vector<Cir3Record>& recs) {
  std::vector<uint8_t> b = {'C','I','R','3'};
  wr32(b, uint32_t(40u + recs.size() * 16u)); wr64(b, e); wr64(b, e + 4u); wr64(b, 0u);
  b.push_back(0u); b.push_back(0u); wr16(b, 1u); wr32(b, uint32_t(recs.size()));
  for (const auto& R : recs) {
    b.push_back(R.Op); b.push_back(R.Width); b.push_back(R.Dst);
    b.push_back(R.Src); b.push_back(R.Src2); b.push_back(R.FlagsMode);
    wr16(b, R.Reserved); wr64(b, R.Imm);
  }
  return b;
}
struct Mem { uint64_t fs_va; uint8_t pg[4096]{}; };
static int mr(void* c, uint64_t a, uint8_t w, uint64_t* o) {
  auto* m = static_cast<Mem*>(c);
  if (a < m->fs_va || a - m->fs_va + w > 4096u) return -1;
  uint64_t v = 0; for (uint8_t i = 0; i < w; ++i) v |= uint64_t(m->pg[a - m->fs_va + i]) << (8 * i);
  *o = v; return 0;
}
static int mp(void*, uint64_t, uint8_t) { return -1; }
static int mw(void*, uint64_t, uint8_t, uint64_t) { return -1; }
int main() {
  const uint64_t RIP = 0x404000ULL, FS = 0x70001000ULL, CANARY = 0x9e3779b97f4a7c00ULL;
  PhysicalRegister r0{0}, r1{1};
  Mem mem{FS}; std::memcpy(mem.pg + 0x28, &CANARY, 8);
  WafexColdIRMemOps mops{&mem, mr, mp, mw};
  alignas(16) uint8_t frame[SnapshotFrameSize]{};
  std::memcpy(frame + SnapshotRip, &RIP, 8); std::memcpy(frame + SnapshotFsBase, &FS, 8);
  std::memcpy(frame + SnapshotGpr + 8, &CANARY, 8);
  auto blob = ser(RIP, {
    {uint8_t(Cir3Op::LoadTls), 8u, r0.Reg, 0u, 0u, kCir3FlagImmMode, 0u, 0x28u},
    {uint8_t(Cir3Op::Sub), 8u, r0.Reg, r0.Reg, r1.Reg, 0u, 0u, 0u},
  });
  WafexColdIR2BResult res{};
  assert(WafexColdIR2BExecute(frame, sizeof(frame), blob.data(), blob.size(), 4u, &mops, &res) == 1);
  uint64_t rax = 0; std::memcpy(&rax, frame + SnapshotGpr, 8);
  assert(rax == 0ULL);
  std::puts("H3_W359_CPP20_PORTABLE_CHECK_PASS=1");
  return 0;
}
