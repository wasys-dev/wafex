// SPDX-License-Identifier: MIT
#include "FEXWasm/AnonymousMapping.h"
#include "FEXWasm/GuestAddressSpace.h"
#include "FEXWasm/GuestMemoryCache.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>

#define CHECK(cond)                                                                  \
  do {                                                                               \
    if (!(cond)) {                                                                   \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      std::abort();                                                                  \
    }                                                                                \
  } while (0)

namespace FEXCore::CPU {
WasmGuestMemoryGuard::WasmGuestMemoryGuard() noexcept = default;
WasmGuestMemoryGuard::~WasmGuestMemoryGuard() = default;
} // namespace FEXCore::CPU

extern "C" void FEXWasmBumpGuestMemoryEpoch() noexcept {}

int main() {
  using FEXCore::CPU::WasmGuestAddressSpace;
  using FEXCore::CPU::WasmGuestMemoryGuard;

  WasmGuestAddressSpace AddressSpace;

  // Enable permissions on empty map so PrepareProtect works.
  {
    WasmGuestAddressSpace::PreparedMappings InitPrepared;
    CHECK(AddressSpace.PrepareCurrentOverlays({}, true, InitPrepared) == 0);
    CHECK(AddressSpace.PublishMappings(std::move(InitPrepared)) == 0);
  }

  // Reserve 64 GiB PROT_NONE at 0x7ff000000000ULL with zero physical backing.
  constexpr uint64_t ReserveBase = 0x7ff000000000ULL;
  constexpr uint64_t ReserveLen = 64ULL * 1024ULL * 1024ULL * 1024ULL;
  auto LazyMap = FEX::HLE::PrepareWasmAnonymousMapping(AddressSpace, ReserveBase, ReserveLen, 0, true, false, false);
  CHECK(LazyMap.has_value());
  CHECK(LazyMap->GuestBase == ReserveBase);
  CHECK(LazyMap->Length == ReserveLen);
  CHECK(LazyMap->Backing == nullptr);
  CHECK(AddressSpace.PublishMappings(std::move(LazyMap->Prepared)) == 0);

  // Verify LazyUnbacked state & Protection fault on access.
  {
    std::vector<WasmGuestAddressSpace::Mapping> Mappings;
    CHECK(AddressSpace.CaptureMappings(Mappings) == 0);
    CHECK(Mappings.size() == 1);
    CHECK(Mappings[0].LazyUnbacked);
    CHECK(!Mappings[0].BackingBase.has_value());
    CHECK(!Mappings[0].BackingOwner);
  }
  {
    WasmGuestMemoryGuard Guard;
    const auto Check = AddressSpace.CheckLocked(ReserveBase + 4096ULL, 4096ULL, WasmGuestAddressSpace::Read, Guard);
    CHECK(Check.Kind == WasmGuestAddressSpace::CheckKind::Protection);
    const auto Trans = AddressSpace.TranslateReadLocked(ReserveBase + 4096ULL, 4096ULL, Guard);
    CHECK(Trans.Kind == WasmGuestAddressSpace::CheckKind::Protection);
    CHECK(!AddressSpace.TryGetFastPathPageLocked(ReserveBase + 4096ULL, Guard).has_value());
  }

  // Commit only the middle 64 KiB with Read|Write via PrepareProtect.
  constexpr uint64_t CommitBase = ReserveBase + 0x100000ULL;
  constexpr uint64_t CommitLen = 64ULL * 1024ULL;
  {
    WasmGuestAddressSpace::PreparedMappings ProtectPrepared;
    CHECK(AddressSpace.PrepareProtect(CommitBase, CommitLen, WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write, ProtectPrepared) ==
          0);
    CHECK(AddressSpace.PublishMappings(std::move(ProtectPrepared)) == 0);
  }

  // Verify split: outer subranges remain LazyUnbacked, middle 64 KiB has zero-initialized backing.
  {
    std::vector<WasmGuestAddressSpace::Mapping> Mappings;
    CHECK(AddressSpace.CaptureMappings(Mappings) == 0);
    CHECK(Mappings.size() == 3);
    CHECK(Mappings[0].Base == ReserveBase && Mappings[0].Length == 0x100000ULL && Mappings[0].LazyUnbacked);
    CHECK(Mappings[1].Base == CommitBase && Mappings[1].Length == CommitLen && !Mappings[1].LazyUnbacked &&
          Mappings[1].BackingBase.has_value() && Mappings[1].BackingOwner != nullptr);
    CHECK(Mappings[2].Base == CommitBase + CommitLen && Mappings[2].LazyUnbacked);
  }

  // Read/write middle 64 KiB cleanly and verify zero-initialization.
  {
    WasmGuestMemoryGuard Guard;
    const auto Trans = AddressSpace.TranslateWriteLocked(CommitBase, CommitLen, Guard);
    CHECK(Trans.Kind == WasmGuestAddressSpace::CheckKind::None);
    CHECK(Trans.Length == CommitLen);
    auto* Ptr = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(Trans.HostAddress));
    for (uint64_t i = 0; i < CommitLen; ++i) {
      CHECK(Ptr[i] == 0);
    }
    std::memset(Ptr, 0x5A, CommitLen);
    CHECK(AddressSpace.TryGetFastPathPageLocked(CommitBase, Guard).has_value());
  }

  // mprotect(PROT_NONE) on committed subrange preserves backing bytes across restore.
  {
    WasmGuestAddressSpace::PreparedMappings NonePrepared;
    CHECK(AddressSpace.PrepareProtect(CommitBase, CommitLen, 0, NonePrepared) == 0);
    CHECK(AddressSpace.PublishMappings(std::move(NonePrepared)) == 0);

    WasmGuestAddressSpace::PreparedMappings RestorePrepared;
    CHECK(AddressSpace.PrepareProtect(CommitBase, CommitLen, WasmGuestAddressSpace::Read, RestorePrepared) == 0);
    CHECK(AddressSpace.PublishMappings(std::move(RestorePrepared)) == 0);

    WasmGuestMemoryGuard Guard;
    const auto Trans = AddressSpace.TranslateReadLocked(CommitBase, 4096ULL, Guard);
    CHECK(Trans.Kind == WasmGuestAddressSpace::CheckKind::None);
    const auto* Ptr = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(Trans.HostAddress));
    CHECK(Ptr[0] == 0x5A && Ptr[4095] == 0x5A);
  }

  // Unmap entire 64 GiB cleanly.
  CHECK(AddressSpace.Unmap(ReserveBase, ReserveLen) == 0);
  {
    std::vector<WasmGuestAddressSpace::Mapping> Mappings;
    CHECK(AddressSpace.CaptureMappings(Mappings) == 0);
    CHECK(Mappings.empty());
  }

  return 0;
}
