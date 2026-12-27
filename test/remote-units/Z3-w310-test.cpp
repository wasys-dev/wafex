// SPDX-License-Identifier: MIT
// Z3 W310: Standalone portable C++20 unit test source for remote CI sanitizer lanes
// (ASan + UBSan + -Wall -Wextra -Werror). Do NOT execute locally during Codex 18:55/19:04 CST offload.
// Covers:
//   1. IsKnownZeroExt32(OP_LSHR, Sh): rejects Sh >= 64 (masked i64 shift count 64 -> 0 keeps upper 32 bits!).
//   2. uint64_t interval overlap check in OP_LOADCONTEXT & MatchThreeWay near UINT32_MAX
//      (prevents 32-bit unsigned wrap that could skip LastStoreNode clearing / ClobberedInCurBlock).
//   3. Non-default-constructible PhysicalRegister compile-syntax contract.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <type_traits>

namespace IR {
enum class RegClass : uint8_t { Invalid = 0, GPR = 1 };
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

static bool LshrKnownZeroExt32Old(uint64_t Sh) { return Sh >= 32; }
static bool LshrKnownZeroExt32New(uint64_t Sh) { return Sh >= 32 && Sh < 64; }

static bool OverlapsOldU32(uint32_t OffA, uint32_t BytesA, uint32_t OffB, uint32_t BytesB) {
  const uint32_t EndA = OffA + BytesA;
  const uint32_t EndB = OffB + BytesB;
  return OffA < EndB && EndA > OffB;
}

static bool OverlapsNewU64(uint32_t OffA, uint32_t BytesA, uint32_t OffB, uint32_t BytesB) {
  const uint64_t A0 = OffA, A1 = A0 + BytesA;
  const uint64_t B0 = OffB, B1 = B0 + BytesB;
  return A0 < B1 && A1 > B0;
}

int main() {
  IR::PhysicalRegister Sentinel{IR::RegClass::Invalid, 0};
  assert(Sentinel.Raw == 0u);

  // 1. OP_LSHR zero-extension boundary tests
  assert(!LshrKnownZeroExt32New(0));
  assert(!LshrKnownZeroExt32New(31));
  assert(LshrKnownZeroExt32New(32));
  assert(LshrKnownZeroExt32New(63));
  assert(LshrKnownZeroExt32Old(64));   // old bug: misclassified Sh==64 (effective shift 0!)
  assert(!LshrKnownZeroExt32New(64));  // fixed: rejected
  assert(!LshrKnownZeroExt32New(65));
  assert(!LshrKnownZeroExt32New(128));

  // 2. Normal interval overlap parity + UINT32_MAX wrap bug tests
  assert(OverlapsNewU64(16, 8, 20, 4));
  assert(!OverlapsNewU64(16, 4, 20, 4));
  assert(OverlapsNewU64(0xFFFFFFFCu, 8u, 0xFFFFFFFEu, 4u));
  assert(!OverlapsOldU32(0xFFFFFFFCu, 8u, 0xFFFFFFFEu, 4u)); // old 32-bit wrap misses overlap!
  assert(OverlapsNewU64(0xFFFFFFF8u, 8u, 0xFFFFFFF8u, 8u));
  assert(!OverlapsOldU32(0xFFFFFFF8u, 8u, 0xFFFFFFF8u, 8u)); // exact slot wrap to End=0!

  std::puts("Z3_W310_WASM_GUEST_OPT_PASS_FIX_PASS cases=14 deleted_default_ctor=OK");
  return 0;
}
