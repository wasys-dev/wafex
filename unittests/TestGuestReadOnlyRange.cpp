// SPDX-License-Identifier: MIT
#include "Interface/Core/Helpers/ReadOnlyRangeCheck.h"
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestBacking.h"
#include "Interface/Core/Runtime/GuestMemoryCache.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace FEXCore::CPU {
WasmGuestMemoryGuard::WasmGuestMemoryGuard() noexcept = default;
WasmGuestMemoryGuard::~WasmGuestMemoryGuard() = default;
} // namespace FEXCore::CPU

extern "C" void WafexBumpGuestMemoryEpoch() noexcept {}

namespace {

void RequireTrue(bool Cond, const char* Expr, int Line) {
  if (!Cond) {
    std::fprintf(stderr, "FAIL line %d: %s\n", Line, Expr);
    std::exit(1);
  }
}

#define REQUIRE(expr) RequireTrue((expr), #expr, __LINE__)

} // namespace

int main() {
  using FEXCore::CPU::IsGuestRangeStrictlyReadOnly;
  using FEXCore::CPU::WasmGuestAddressSpace;
  using FEXCore::CPU::WasmGuestBacking;
  using FEXCore::CPU::WasmGuestMemoryReadGuard;

  constexpr uint64_t Page = 4096;
  constexpr uint64_t Base = 0x100000ULL;
  auto Backing = WasmGuestBacking::Allocate(Page * 4);
  REQUIRE(static_cast<bool>(Backing));

  WasmGuestAddressSpace::Mapping Map[4] {};
  // Page 0: R-, Page 1: RW, Page 2: R-, Page 3: R-
  for (uint64_t i = 0; i < 4; ++i) {
    Map[i].Base = Base + i * Page;
    Map[i].Length = Page;
    Map[i].Protection = (i == 1) ? (WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write) : WasmGuestAddressSpace::Read;
    Map[i].MaximumProtection = WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write;
    Map[i].BackingBase = Backing->HostBase() + i * Page;
    Map[i].BackingOwner = Backing;
  }

  WasmGuestAddressSpace AS;
  REQUIRE(AS.ReplaceMappings(Map) == 0);
  WasmGuestMemoryReadGuard Guard;

  // Single R- page and contiguous [R-, R-] range are strictly read-only.
  REQUIRE(IsGuestRangeStrictlyReadOnly(AS, Base, Page, Guard));
  REQUIRE(IsGuestRangeStrictlyReadOnly(AS, Base + 2 * Page, 2 * Page, Guard));

  // Single RW page is rejected.
  REQUIRE(!IsGuestRangeStrictlyReadOnly(AS, Base + Page, Page, Guard));

  // Mixed [R-, RW] and [RW, R-] ranges MUST be rejected even though
  // CheckLocked(..., Write) returns CheckKind::Protection for both.
  const auto OldCheckMixed1 = AS.CheckLocked(Base, 2 * Page, WasmGuestAddressSpace::Write, Guard);
  const auto OldCheckMixed2 = AS.CheckLocked(Base + Page, 2 * Page, WasmGuestAddressSpace::Write, Guard);
  REQUIRE(OldCheckMixed1.Kind == WasmGuestAddressSpace::CheckKind::Protection);
  REQUIRE(OldCheckMixed2.Kind == WasmGuestAddressSpace::CheckKind::Protection);
  REQUIRE(!IsGuestRangeStrictlyReadOnly(AS, Base, 2 * Page, Guard));
  REQUIRE(!IsGuestRangeStrictlyReadOnly(AS, Base + Page, 2 * Page, Guard));
  REQUIRE(!IsGuestRangeStrictlyReadOnly(AS, Base, 4 * Page, Guard));

  // Unmapped trailing page is rejected.
  REQUIRE(!IsGuestRangeStrictlyReadOnly(AS, Base + 3 * Page, 2 * Page, Guard));

  std::printf("PASS GuestReadOnlyRange cases=4\n");
  return 0;
}
