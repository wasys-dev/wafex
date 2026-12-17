// SPDX-License-Identifier: MIT
// Standalone host check:
// c++ -std=c++20 -ISource -IExternal/FEX/FEXCore/include \
//   test/guest-address-space-maximum-protection.cpp Source/Interface/Core/Runtime/GuestAddressSpace.cpp \
//   -o /tmp/guest-address-space-maximum-protection && /tmp/guest-address-space-maximum-protection
#include "Interface/Core/Runtime/GuestAddressSpace.h"

#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <span>
#include <utility>
#include <vector>

namespace {
constexpr uint64_t Base = 0x50000000;
constexpr uint64_t PageSize = 4096;
constexpr uint32_t ReadOnly = FEXCore::CPU::WasmGuestAddressSpace::Read;
constexpr uint32_t ReadWrite = ReadOnly | FEXCore::CPU::WasmGuestAddressSpace::Write;
thread_local uint32_t GuardDepth {};

int Fail(int Code, const char* Message) {
  std::fprintf(stderr, "FAIL %d: %s\n", Code, Message);
  return Code;
}

#define REQUIRE(Condition, Code, Message) \
  do { \
    if (!(Condition)) { \
      return Fail((Code), (Message)); \
    } \
  } while (false)
} // namespace

namespace FEXCore::CPU {
WasmGuestMemoryGuard::WasmGuestMemoryGuard() noexcept {
  ++GuardDepth;
}

WasmGuestMemoryGuard::~WasmGuestMemoryGuard() {
  --GuardDepth;
}
} // namespace FEXCore::CPU

int main() {
  using FEXCore::CPU::WasmGuestAddressSpace;

  WasmGuestAddressSpace ReadOnlySpace;
  REQUIRE(ReadOnlySpace.GetIdentity() != 0, 1, "address-space identity was not initialized");
  const WasmGuestAddressSpace::Mapping ReadOnlyMapping {
    .Base = Base,
    .Length = PageSize,
    .Protection = ReadOnly,
    .MaximumProtection = ReadOnly,
  };
  WasmGuestAddressSpace::PreparedMappings ReadOnlyPrepared;
  REQUIRE(ReadOnlySpace.PrepareMappings(std::span {&ReadOnlyMapping, std::size_t {1}}, ReadOnlyPrepared) == 0, 2,
          "preparing read-only mapping failed");
  REQUIRE(ReadOnlySpace.PublishMappings(std::move(ReadOnlyPrepared)) == 0, 3, "publishing read-only mapping failed");

  WasmGuestAddressSpace::PreparedMappings PreservedPrepared;
  REQUIRE(ReadOnlySpace.PrepareProtect(Base, PageSize, ReadOnly, PreservedPrepared) == 0, 4,
          "preparing an allowed read-only protection failed");
  REQUIRE(ReadOnlySpace.PrepareProtect(Base, PageSize, ReadWrite, PreservedPrepared) == -EACCES, 5,
          "protection exceeding the backing maximum did not return EACCES");
  REQUIRE(ReadOnlySpace.PublishMappings(std::move(PreservedPrepared)) == 0, 6,
          "failed protection request replaced the previous prepared token");

  std::vector<WasmGuestAddressSpace::Mapping> Captured;
  REQUIRE(ReadOnlySpace.CaptureMappings(Captured) == 0 && Captured.size() == 1, 7,
          "capturing the read-only mapping failed");
  REQUIRE(Captured[0].Protection == ReadOnly && Captured[0].MaximumProtection == ReadOnly, 8,
          "capture lost the current or maximum protection");
  REQUIRE(ReadOnlySpace.Protect(Base, PageSize, ReadWrite) == -EACCES, 9,
          "direct protect exceeded the backing maximum");
  Captured.clear();
  REQUIRE(ReadOnlySpace.CaptureMappings(Captured) == 0 && Captured.size() == 1 && Captured[0].Protection == ReadOnly &&
            Captured[0].MaximumProtection == ReadOnly,
          10, "failed direct protect changed the published snapshot");

  // A single region split by protect must keep the maximum in each fragment,
  // and can merge again only when all protection metadata agrees.
  WasmGuestAddressSpace SplitSpace;
  const WasmGuestAddressSpace::Mapping ThreePages {
    .Base = Base,
    .Length = PageSize * 3,
    .Protection = ReadOnly,
    .MaximumProtection = ReadOnly,
  };
  WasmGuestAddressSpace::PreparedMappings SplitPrepared;
  REQUIRE(SplitSpace.PrepareMappings(std::span {&ThreePages, std::size_t {1}}, SplitPrepared) == 0, 11,
          "preparing split test mapping failed");
  REQUIRE(SplitSpace.PublishMappings(std::move(SplitPrepared)) == 0, 12, "publishing split test mapping failed");
  REQUIRE(SplitSpace.Protect(Base + PageSize, PageSize, 0) == 0, 13, "protecting middle page failed");
  REQUIRE(SplitSpace.CaptureMappings(Captured) == 0 && Captured.size() == 3, 14,
          "protection change did not split the mapping");
  for (const auto& Mapping : Captured) {
    REQUIRE(Mapping.MaximumProtection == ReadOnly, 15, "split fragment lost its maximum protection");
  }
  REQUIRE(SplitSpace.Protect(Base + PageSize, PageSize, ReadOnly) == 0, 16, "restoring middle page failed");
  Captured.clear();
  REQUIRE(SplitSpace.CaptureMappings(Captured) == 0 && Captured.size() == 1 && Captured[0].MaximumProtection == ReadOnly,
          17, "matching fragments did not merge with their maximum protection intact");

  // Adjacent regions with distinct maxima must stay distinct and a cross-region
  // request that exceeds either maximum must leave both unchanged.
  WasmGuestAddressSpace MixedSpace;
  const std::array<WasmGuestAddressSpace::Mapping, 2> MixedMappings {{
    {.Base = Base, .Length = PageSize, .Protection = ReadOnly, .MaximumProtection = ReadOnly},
    {.Base = Base + PageSize, .Length = PageSize, .Protection = ReadOnly, .MaximumProtection = ReadWrite},
  }};
  WasmGuestAddressSpace::PreparedMappings MixedPrepared;
  REQUIRE(MixedSpace.PrepareMappings(MixedMappings, MixedPrepared) == 0, 18, "preparing mixed mappings failed");
  REQUIRE(MixedSpace.PublishMappings(std::move(MixedPrepared)) == 0, 19, "publishing mixed mappings failed");
  REQUIRE(MixedSpace.CaptureMappings(Captured) == 0 && Captured.size() == 2, 20,
          "regions with different maximum protections were merged");
  REQUIRE(Captured[0].MaximumProtection == ReadOnly && Captured[1].MaximumProtection == ReadWrite, 21,
          "capture lost distinct maximum protections");
  WasmGuestAddressSpace::PreparedMappings MixedProtect;
  REQUIRE(MixedSpace.PrepareProtect(Base, PageSize * 2, ReadWrite, MixedProtect) == -EACCES, 22,
          "cross-region protection exceeding one maximum did not fail");
  Captured.clear();
  REQUIRE(MixedSpace.CaptureMappings(Captured) == 0 && Captured.size() == 2 && Captured[0].Protection == ReadOnly &&
            Captured[1].Protection == ReadOnly,
          23, "failed cross-region protection partially changed the map");
  REQUIRE(MixedSpace.PrepareProtect(Base + PageSize, PageSize, ReadWrite, MixedProtect) == 0, 24,
          "protection within the second region's maximum was rejected");
  REQUIRE(MixedSpace.PublishMappings(std::move(MixedProtect)) == 0, 25, "publishing allowed protection failed");
  Captured.clear();
  REQUIRE(MixedSpace.CaptureMappings(Captured) == 0 && Captured.size() == 2 && Captured[0].MaximumProtection == ReadOnly &&
            Captured[1].MaximumProtection == ReadWrite && Captured[1].Protection == ReadWrite,
          26, "successful protection changed maximum-permission metadata");

  // The direct mapping APIs preserve their existing defaults and can accept an
  // explicit maximum for file-backed callers.
  WasmGuestAddressSpace DirectSpace;
  REQUIRE(DirectSpace.MapBacking(Base, Base, PageSize, ReadOnly, false, {}, ReadOnly) == 0, 27,
          "MapBacking rejected an explicit read-only maximum");
  REQUIRE(DirectSpace.Protect(Base, PageSize, ReadWrite) == -EACCES, 28,
          "MapBacking did not retain its explicit maximum");
  WasmGuestAddressSpace DefaultSpace;
  REQUIRE(DefaultSpace.Map(Base, PageSize, ReadOnly) == 0, 29, "legacy map failed");
  REQUIRE(DefaultSpace.Protect(Base, PageSize, ReadWrite) == 0, 30,
          "legacy map did not retain the all-permissions default");

  std::puts("GUEST_ADDRESS_SPACE_MAX_PROTECTION_OK");
  return 0;
}
