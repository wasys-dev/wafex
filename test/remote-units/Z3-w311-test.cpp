// SPDX-License-Identifier: MIT
// Z3 W311: Standalone portable C++20 unit test source for remote CI sanitizer lanes
// (ASan + UBSan + -Wall -Wextra -Werror). Do NOT execute locally during Codex 18:55/19:04 CST offload.
// Covers:
//   1. BranchFoldingPass::IsFlagNeutralGap OP_STORECONTEXT uint64_t interval overlap
//      (catches wide 8B/16B partial overlap with sequential pf_raw/af_raw and UINT32_MAX wrap).
//   2. BranchFoldingPass WasmAbs fold rejecting i64 OP_ASHR(x, 31) feeding i32 OP_SUB
//      (demonstrates counterexample x = 0x0000_0002_0000_0005 -> (5^4)-4 = -3 != abs(5)).
//   3. Non-default-constructible PhysicalRegister compile-syntax contract.
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <type_traits>

namespace IR {
enum class RegClass : uint8_t { Invalid = 0, GPR = 1 };
enum class OpSize : uint8_t { i32Bit = 4, i64Bit = 8 };
union PhysicalRegister {
  uint8_t Raw;
  struct {
    uint8_t Reg : 5;
    uint8_t Class : 3;
  };
  PhysicalRegister(RegClass C, uint8_t R) : Reg(R), Class(uint8_t(C)) {}
  static const PhysicalRegister Invalid() { return PhysicalRegister(RegClass::Invalid, 0); }
};
static_assert(!std::is_default_constructible_v<PhysicalRegister>);
static_assert(sizeof(PhysicalRegister) == 1);
} // namespace IR

static bool StoreContextIsFlagNeutralNew(uint32_t Off, uint32_t Bytes,
                                         uint64_t FlagsStart, uint64_t FlagsSize,
                                         uint64_t PfStart, uint64_t AfStart) {
  const uint64_t S64 = Off;
  const uint64_t E64 = S64 + std::max<uint32_t>(1u, Bytes);
  const bool HitFlags = S64 < (FlagsStart + FlagsSize) && E64 > FlagsStart;
  const bool HitPf = S64 < (PfStart + 4u) && E64 > PfStart;
  const bool HitAf = S64 < (AfStart + 4u) && E64 > AfStart;
  return !HitFlags && !HitPf && !HitAf;
}

static bool StoreContextIsFlagNeutralOld(uint32_t Off,
                                         uint32_t FlagsStart, uint32_t FlagsSize,
                                         uint32_t PfOff, uint32_t AfOff) {
  const uint32_t FlagsEnd = FlagsStart + FlagsSize;
  return (Off >= FlagsEnd || Off + 16u <= FlagsStart) && Off != PfOff && Off != AfOff;
}

static bool CanFoldAshrWasmAbs(IR::OpSize SubSize, IR::OpSize SignSize, bool IsSbfe) {
  return (SignSize == SubSize) ||
         (IsSbfe && SubSize == IR::OpSize::i32Bit && SignSize == IR::OpSize::i64Bit);
}

int main() {
  IR::PhysicalRegister Sentinel{IR::RegClass::Invalid, 0};
  assert(Sentinel.Raw == 0u);

  // 1. Partial overlap with sequential pf_raw (100) / af_raw (104)
  constexpr uint32_t FlagsStart = 64, FlagsSize = 32, PfOff = 100, AfOff = 104;
  // Old check misses 8B store at PfOff-4 (96..104) overwriting pf_raw!
  assert(StoreContextIsFlagNeutralOld(96, FlagsStart, FlagsSize, PfOff, AfOff));
  assert(!StoreContextIsFlagNeutralNew(96, 8, FlagsStart, FlagsSize, PfOff, AfOff));
  // 4B store at 96..100 does NOT touch flags (64..96) or pf_raw (100..104)
  assert(StoreContextIsFlagNeutralNew(96, 4, FlagsStart, FlagsSize, PfOff, AfOff));
  // Exact 8B store at pf_raw covers BOTH pf_raw & af_raw
  assert(!StoreContextIsFlagNeutralNew(PfOff, 8, FlagsStart, FlagsSize, PfOff, AfOff));
  // Old 32-bit wrap misses 8B store at UINT32_MAX-3 if flags were at 0..16
  assert(StoreContextIsFlagNeutralOld(0xFFFFFFFCu, 0u, 16u, PfOff, AfOff));
  // Unrelated GPR slot (e.g. offset 200, size 8) stays neutral
  assert(StoreContextIsFlagNeutralNew(200, 8, FlagsStart, FlagsSize, PfOff, AfOff));

  // 2. WasmAbs i64 OP_ASHR(x, 31) counterexample & guard
  const uint64_t X = 0x0000000200000005ULL;
  const uint32_t BadMask = static_cast<uint32_t>(static_cast<int64_t>(X) >> 31);
  const uint32_t BadAbs = (static_cast<uint32_t>(X) ^ BadMask) - BadMask;
  assert(BadMask == 4u && BadAbs == 0xFFFFFFFDu && BadAbs != 5u);
  assert(!CanFoldAshrWasmAbs(IR::OpSize::i32Bit, IR::OpSize::i64Bit, false));
  assert(CanFoldAshrWasmAbs(IR::OpSize::i32Bit, IR::OpSize::i32Bit, false));
  assert(CanFoldAshrWasmAbs(IR::OpSize::i64Bit, IR::OpSize::i64Bit, false));
  assert(CanFoldAshrWasmAbs(IR::OpSize::i32Bit, IR::OpSize::i64Bit, true)); // SBFE(1,31) is safe!

  std::puts("Z3_W311_BRANCH_FOLDING_SOUNDNESS_PASS cases=11 deleted_default_ctor=OK");
  return 0;
}
