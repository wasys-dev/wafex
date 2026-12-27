// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/AnonymousMapping.h"
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestBacking.h"
#include "Interface/Core/Runtime/GuestMemoryCache.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>
#include <unistd.h>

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

extern "C" void WafexBumpGuestMemoryEpoch() noexcept {}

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

  // (a) PrepareCurrentOverlays with LazyUnbacked=true on a previously committed PROT_NONE slice
  // releases its BackingOwner, and subsequent Protect(..., Read|Write) allocates a fresh zero-filled page.
  {
    std::weak_ptr<void> WeakBacking;
    uint32_t MaxProt = 0;
    {
      std::vector<WasmGuestAddressSpace::Mapping> Mappings;
      CHECK(AddressSpace.CaptureMappings(Mappings) == 0);
      CHECK(Mappings.size() == 3);
      CHECK(Mappings[1].Base == CommitBase && Mappings[1].BackingOwner != nullptr);
      WeakBacking = Mappings[1].BackingOwner;
      MaxProt = Mappings[1].MaximumProtection;
    }

    WasmGuestAddressSpace::PreparedMappings NonePrepared;
    CHECK(AddressSpace.PrepareProtect(CommitBase, CommitLen, 0, NonePrepared) == 0);
    CHECK(AddressSpace.PublishMappings(std::move(NonePrepared)) == 0);
    CHECK(!WeakBacking.expired());

    const WasmGuestAddressSpace::Mapping DecommitOverlay {
      .Base = CommitBase,
      .Length = CommitLen,
      .Protection = 0,
      .BackingBase = std::nullopt,
      .BackingOwner = {},
      .MaximumProtection = MaxProt,
      .LazyUnbacked = true,
    };
    const std::vector<WasmGuestAddressSpace::Mapping> DecommitOverlays {DecommitOverlay};
    WasmGuestAddressSpace::PreparedMappings DecommitPrepared;
    CHECK(AddressSpace.PrepareCurrentOverlays(DecommitOverlays, false, DecommitPrepared) == 0);
    CHECK(AddressSpace.PublishMappings(std::move(DecommitPrepared)) == 0);
    CHECK(WeakBacking.expired());

    {
      std::vector<WasmGuestAddressSpace::Mapping> Mappings;
      CHECK(AddressSpace.CaptureMappings(Mappings) == 0);
      bool FoundLazy = false;
      for (const auto& Mapping : Mappings) {
        if (Mapping.Base <= CommitBase && Mapping.Base + Mapping.Length >= CommitBase + CommitLen) {
          CHECK(Mapping.LazyUnbacked);
          CHECK(!Mapping.BackingBase.has_value());
          CHECK(!Mapping.BackingOwner);
          FoundLazy = true;
        }
      }
      CHECK(FoundLazy);
    }

    WasmGuestAddressSpace::PreparedMappings RecommitPrepared;
    CHECK(AddressSpace.PrepareProtect(CommitBase, CommitLen, WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write, RecommitPrepared) == 0);
    CHECK(AddressSpace.PublishMappings(std::move(RecommitPrepared)) == 0);

    WasmGuestMemoryGuard Guard;
    const auto Trans = AddressSpace.TranslateReadLocked(CommitBase, 4096ULL, Guard);
    CHECK(Trans.Kind == WasmGuestAddressSpace::CheckKind::None);
    const auto* Ptr = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(Trans.HostAddress));
    for (uint64_t i = 0; i < 4096ULL; ++i) {
      CHECK(Ptr[i] == 0);
    }
  }

  // (b) Mixed committed + LazyUnbacked subrange split/unmap/protect invariants.
  {
    constexpr uint64_t MixedBase = ReserveBase + 0x200000ULL;
    constexpr uint64_t MixedCommitLen = 4ULL * 4096ULL;
    {
      WasmGuestAddressSpace::PreparedMappings CommitPrepared;
      CHECK(AddressSpace.PrepareProtect(MixedBase, MixedCommitLen, WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write, CommitPrepared) ==
            0);
      CHECK(AddressSpace.PublishMappings(std::move(CommitPrepared)) == 0);
      WasmGuestMemoryGuard Guard;
      const auto Trans = AddressSpace.TranslateWriteLocked(MixedBase, MixedCommitLen, Guard);
      CHECK(Trans.Kind == WasmGuestAddressSpace::CheckKind::None);
      auto* Ptr = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(Trans.HostAddress));
      std::memset(Ptr, 0xAB, MixedCommitLen);
    }

    // Protect a range spanning 1 LazyUnbacked page + 2 committed pages.
    constexpr uint64_t SpanBase = MixedBase - 4096ULL;
    constexpr uint64_t SpanLen = 3ULL * 4096ULL;
    {
      WasmGuestAddressSpace::PreparedMappings SpanPrepared;
      CHECK(AddressSpace.PrepareProtect(SpanBase, SpanLen, WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write, SpanPrepared) == 0);
      CHECK(AddressSpace.PublishMappings(std::move(SpanPrepared)) == 0);

      WasmGuestMemoryGuard Guard;
      const auto NewPage = AddressSpace.TranslateReadLocked(SpanBase, 4096ULL, Guard);
      CHECK(NewPage.Kind == WasmGuestAddressSpace::CheckKind::None);
      const auto* NewPtr = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(NewPage.HostAddress));
      for (uint64_t i = 0; i < 4096ULL; ++i) {
        CHECK(NewPtr[i] == 0);
      }

      const auto OldPages = AddressSpace.TranslateReadLocked(MixedBase, MixedCommitLen, Guard);
      CHECK(OldPages.Kind == WasmGuestAddressSpace::CheckKind::None);
      const auto* OldPtr = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(OldPages.HostAddress));
      for (uint64_t i = 0; i < MixedCommitLen; ++i) {
        CHECK(OldPtr[i] == 0xAB);
      }
    }

    // Unmap a subrange spanning the newly committed page and first old committed page.
    CHECK(AddressSpace.Unmap(SpanBase, 2ULL * 4096ULL) == 0);
    {
      WasmGuestMemoryGuard Guard;
      const auto HoleCheck = AddressSpace.CheckLocked(SpanBase, 4096ULL, WasmGuestAddressSpace::Read, Guard);
      CHECK(HoleCheck.Kind == WasmGuestAddressSpace::CheckKind::Unmapped);
      const auto TailRead = AddressSpace.TranslateReadLocked(MixedBase + 4096ULL, 3ULL * 4096ULL, Guard);
      CHECK(TailRead.Kind == WasmGuestAddressSpace::CheckKind::None);
      const auto* TailPtr = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(TailRead.HostAddress));
      for (uint64_t i = 0; i < 3ULL * 4096ULL; ++i) {
        CHECK(TailPtr[i] == 0xAB);
      }
      const auto OuterCheck = AddressSpace.CheckLocked(MixedBase + MixedCommitLen, 4096ULL, WasmGuestAddressSpace::Read, Guard);
      CHECK(OuterCheck.Kind == WasmGuestAddressSpace::CheckKind::Protection);
    }
  }

  // Unmap entire 64 GiB cleanly.
  CHECK(AddressSpace.Unmap(ReserveBase, ReserveLen) == 0);
  {
    std::vector<WasmGuestAddressSpace::Mapping> Mappings;
    CHECK(AddressSpace.CaptureMappings(Mappings) == 0);
    CHECK(Mappings.empty());
  }

  // (c) Wine RtlCreateHeap pattern: 16 MiB PROT_NONE LazyUnbacked reserve,
  // commit 64 KiB, commit adjacent 64 KiB, set/clear guard page, and verify 1-entry fast-path cache.
  {
    constexpr uint64_t HeapBase = 0x10000000ULL;
    constexpr uint64_t HeapReserveLen = 16ULL * 1024ULL * 1024ULL;
    constexpr uint64_t ChunkLen = 64ULL * 1024ULL;
    auto HeapMap = FEX::HLE::PrepareWasmAnonymousMapping(AddressSpace, HeapBase, HeapReserveLen, 0, true, false, false);
    CHECK(HeapMap.has_value());
    CHECK(AddressSpace.PublishMappings(std::move(HeapMap->Prepared)) == 0);

    // Commit first 64 KiB (Read|Write).
    {
      WasmGuestAddressSpace::PreparedMappings P1;
      CHECK(AddressSpace.PrepareProtect(HeapBase, ChunkLen, WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write, P1) == 0);
      CHECK(AddressSpace.PublishMappings(std::move(P1)) == 0);
    }
    {
      WasmGuestMemoryGuard Guard;
      const auto W1 = AddressSpace.TranslateWriteLocked(HeapBase, ChunkLen, Guard);
      CHECK(W1.Kind == WasmGuestAddressSpace::CheckKind::None && W1.Length == ChunkLen);
      auto* Ptr = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(W1.HostAddress));
      for (uint64_t i = 0; i < ChunkLen; ++i) CHECK(Ptr[i] == 0);
      std::memset(Ptr, 0xCD, ChunkLen);

      const uint64_t HitsBefore = AddressSpace.GetLastMappingCacheHits();
      CHECK(AddressSpace.CheckLocked(HeapBase + 4096ULL, 4096ULL, WasmGuestAddressSpace::Read, Guard).Kind ==
            WasmGuestAddressSpace::CheckKind::None);
      CHECK(AddressSpace.TranslateReadLocked(HeapBase + 8192ULL, 4096ULL, Guard).Kind ==
            WasmGuestAddressSpace::CheckKind::None);
      CHECK(AddressSpace.TryGetFastPathPageLocked(HeapBase + 12288ULL, Guard).has_value());
      CHECK(AddressSpace.GetLastMappingCacheHits() >= HitsBefore + 3);
    }

    // Commit adjacent 64 KiB (HeapBase + ChunkLen).
    {
      WasmGuestAddressSpace::PreparedMappings P2;
      CHECK(AddressSpace.PrepareProtect(HeapBase + ChunkLen, ChunkLen,
                                        WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write, P2) == 0);
      CHECK(AddressSpace.PublishMappings(std::move(P2)) == 0);
    }
    {
      WasmGuestMemoryGuard Guard;
      const auto W2 = AddressSpace.TranslateWriteLocked(HeapBase + ChunkLen, ChunkLen, Guard);
      CHECK(W2.Kind == WasmGuestAddressSpace::CheckKind::None && W2.Length == ChunkLen);
      std::memset(reinterpret_cast<void*>(static_cast<uintptr_t>(W2.HostAddress)), 0xEF, ChunkLen);
      const auto R1 = AddressSpace.TranslateReadLocked(HeapBase, ChunkLen, Guard);
      CHECK(R1.Kind == WasmGuestAddressSpace::CheckKind::None);
      CHECK(*reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(R1.HostAddress)) == 0xCD);
      // 2-way MRU mapping cache: alternating between HeapBase and HeapBase + ChunkLen hits cache.
      const uint64_t AltHitsBefore = AddressSpace.GetLastMappingCacheHits();
      CHECK(AddressSpace.CheckLocked(HeapBase + ChunkLen, 4096ULL, WasmGuestAddressSpace::Read, Guard).Kind ==
            WasmGuestAddressSpace::CheckKind::None);
      CHECK(AddressSpace.CheckLocked(HeapBase, 4096ULL, WasmGuestAddressSpace::Read, Guard).Kind ==
            WasmGuestAddressSpace::CheckKind::None);
      CHECK(AddressSpace.TranslateReadLocked(HeapBase + ChunkLen, 4096ULL, Guard).Kind ==
            WasmGuestAddressSpace::CheckKind::None);
      CHECK(AddressSpace.GetLastMappingCacheHits() >= AltHitsBefore + 3);
      // Tail remains LazyUnbacked.
      CHECK(AddressSpace.CheckLocked(HeapBase + 2 * ChunkLen, 4096ULL, WasmGuestAddressSpace::Read, Guard).Kind ==
            WasmGuestAddressSpace::CheckKind::Protection);
    }

    // Set 4 KiB guard page at HeapBase + 4096, verify fault (cache invalidated), then clear guard page.
    constexpr uint64_t GuardAddr = HeapBase + 4096ULL;
    {
      WasmGuestAddressSpace::PreparedMappings PgSet;
      CHECK(AddressSpace.PrepareProtect(GuardAddr, 4096ULL, 0, PgSet) == 0);
      CHECK(AddressSpace.PublishMappings(std::move(PgSet)) == 0);
    }
    {
      WasmGuestMemoryGuard Guard;
      CHECK(AddressSpace.CheckLocked(GuardAddr, 4096ULL, WasmGuestAddressSpace::Read, Guard).Kind ==
            WasmGuestAddressSpace::CheckKind::Protection);
      CHECK(!AddressSpace.TryGetFastPathPageLocked(GuardAddr, Guard).has_value());
    }
    {
      WasmGuestAddressSpace::PreparedMappings PgClear;
      CHECK(AddressSpace.PrepareProtect(GuardAddr, 4096ULL, WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write, PgClear) == 0);
      CHECK(AddressSpace.PublishMappings(std::move(PgClear)) == 0);
    }
    {
      WasmGuestMemoryGuard Guard;
      const auto Restored = AddressSpace.TranslateReadLocked(GuardAddr, 4096ULL, Guard);
      CHECK(Restored.Kind == WasmGuestAddressSpace::CheckKind::None);
      CHECK(*reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(Restored.HostAddress)) == 0xCD);
    }

    CHECK(AddressSpace.Unmap(HeapBase, HeapReserveLen) == 0);
  }

  // Wave 122 Sprint #23: PrepareWasmAnonymousMapping fast-fail & guest-placement checks.
  {
    // Invalid protection bits -> EINVAL; exceeding MaximumProtection -> EACCES.
    errno = 0;
    CHECK(!FEX::HLE::PrepareWasmAnonymousMapping(AddressSpace, 0, 4096, 0x80u, false, false, false).has_value());
    CHECK(errno == EINVAL);

    errno = 0;
    CHECK(!FEX::HLE::PrepareWasmAnonymousMapping(AddressSpace, 0, 4096, WasmGuestAddressSpace::Write, false, false, false, 0, {},
                                                 WasmGuestAddressSpace::Read)
             .has_value());
    CHECK(errno == EACCES);

    // Oversized length exceeding GuestAddressLimit fast-fails with ENOMEM without backing allocation.
    constexpr uint64_t SmallLimit = 1ULL << 20;
    errno = 0;
    CHECK(!FEX::HLE::PrepareWasmAnonymousMapping(AddressSpace, 0, SmallLimit, WasmGuestAddressSpace::Read, false, false, false, SmallLimit)
             .has_value());
    CHECK(errno == ENOMEM);

    // Unaligned length rounds up to 4 KiB page boundary on lazy PROT_NONE reservation.
    auto RoundedLazy =
      FEX::HLE::PrepareWasmAnonymousMapping(AddressSpace, 0x10000000ULL, 4097ULL, 0, false, false, false, 1ULL << 32);
    CHECK(RoundedLazy.has_value());
    CHECK(RoundedLazy->Length == 8192ULL);
    CHECK((RoundedLazy->GuestBase & 4095ULL) == 0);
    CHECK(RoundedLazy->GuestBase + RoundedLazy->Length <= (1ULL << 32));

    // Wave 154c regression: Protection != 0 with GuestAddressLimit != 0 (MAP_32BIT) must
    // preserve *SelectedAddress instead of overwriting GuestBase with HostBase (> 4 GiB).
    auto Map32Bit = FEX::HLE::PrepareWasmAnonymousMapping(
      AddressSpace, 0x10000000ULL, 4096ULL, WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write, false, false, false, 1ULL << 32);
    CHECK(Map32Bit.has_value());
    CHECK((Map32Bit->GuestBase & 4095ULL) == 0);
    CHECK(Map32Bit->GuestBase + Map32Bit->Length <= (1ULL << 32));

    // Wave 155: O(log N) MAP_FIXED_NOREPLACE (-EEXIST) overlap checks against prev/next neighbors.
    constexpr uint64_t NoReplaceBase = 0x30000000ULL;
    auto LeftMap = FEX::HLE::PrepareWasmAnonymousMapping(AddressSpace, NoReplaceBase, 8192ULL, 0, false, true, false);
    CHECK(LeftMap.has_value());
    CHECK(AddressSpace.PublishMappings(std::move(LeftMap->Prepared)) == 0);

    auto RightMap = FEX::HLE::PrepareWasmAnonymousMapping(AddressSpace, NoReplaceBase + 16384ULL, 8192ULL, 0, false, true, false);
    CHECK(RightMap.has_value());
    CHECK(AddressSpace.PublishMappings(std::move(RightMap->Prepared)) == 0);

    errno = 0;
    CHECK(!FEX::HLE::PrepareWasmAnonymousMapping(AddressSpace, NoReplaceBase + 4096ULL, 8192ULL, 0, false, true, false).has_value());
    CHECK(errno == EEXIST);

    errno = 0;
    CHECK(!FEX::HLE::PrepareWasmAnonymousMapping(AddressSpace, NoReplaceBase + 12288ULL, 8192ULL, 0, false, true, false).has_value());
    CHECK(errno == EEXIST);

    auto GapMap = FEX::HLE::PrepareWasmAnonymousMapping(AddressSpace, NoReplaceBase + 8192ULL, 8192ULL, 0, false, true, false);
    CHECK(GapMap.has_value());
    CHECK(AddressSpace.PublishMappings(std::move(GapMap->Prepared)) == 0);

    // MapBacking bounds, alignment, overflow, and protection checks.
    CHECK(AddressSpace.MapBacking(0x40001000ULL, 0x40001000ULL, 0, WasmGuestAddressSpace::Read, false) == -EINVAL);
    CHECK(AddressSpace.MapBacking(0x40001001ULL, 0x40001001ULL, 4096ULL, WasmGuestAddressSpace::Read, false) == -EINVAL);
    CHECK(AddressSpace.MapBacking(std::numeric_limits<uint64_t>::max() - 4095ULL, 0x40001000ULL, 8192ULL,
                                  WasmGuestAddressSpace::Read, false) == -EINVAL);
    CHECK(AddressSpace.MapBacking(0x40001000ULL, std::numeric_limits<uint64_t>::max() - 4095ULL, 8192ULL,
                                  WasmGuestAddressSpace::Read, false) == -EINVAL);
    CHECK(AddressSpace.MapBacking(0x40001000ULL, 0x40001000ULL, 4096ULL,
                                  WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write, false, {},
                                  WasmGuestAddressSpace::Read) == -EACCES);

    // Highest valid page-aligned range and wraparound rejection.
    constexpr uint64_t LastPage = std::numeric_limits<uint64_t>::max() - 4095ULL - 4096ULL;
    CHECK(AddressSpace.MapBacking(LastPage, 0x40002000ULL, 4096ULL, WasmGuestAddressSpace::Read, false) == 0);
    CHECK(AddressSpace.MapBacking(LastPage, 0x40002000ULL, 8192ULL, WasmGuestAddressSpace::Read, true) == -EINVAL);
    CHECK(AddressSpace.MapBacking(std::numeric_limits<uint64_t>::max() - 4095ULL, 0x40002000ULL, 4096ULL,
                                  WasmGuestAddressSpace::Read, false) == -EINVAL);
    CHECK(AddressSpace.Unmap(LastPage, 8192ULL) == -EINVAL);
    CHECK(AddressSpace.Protect(LastPage, 8192ULL, WasmGuestAddressSpace::Read) == -EINVAL);
    CHECK(AddressSpace.Unmap(LastPage, 4096ULL) == 0);

    // Range splitting & re-merging across Map(Replace=true), Protect, and Unmap.
    CHECK(AddressSpace.MapBacking(0x50000000ULL, 0x60000000ULL, 4096ULL * 4,
                                  WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write, false) == 0);
    CHECK(AddressSpace.Protect(0x50001000ULL, 4096ULL, WasmGuestAddressSpace::Read) == 0);
    CHECK(AddressSpace.Protect(0x50001000ULL, 4096ULL, WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write) == 0);
    CHECK(AddressSpace.Unmap(0x50001000ULL, 4096ULL * 2) == 0);
    CHECK(AddressSpace.MapBacking(0x50001000ULL, 0x60001000ULL, 4096ULL * 2,
                                  WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write, false) == 0);
    std::vector<WasmGuestAddressSpace::Mapping> Captured;
    CHECK(AddressSpace.CaptureMappings(Captured) == 0);
    bool FoundMerged = false;
    for (const auto& Entry : Captured) {
      if (Entry.Base == 0x50000000ULL) {
        CHECK(Entry.Length == 4096ULL * 4);
        CHECK(Entry.BackingBase == 0x60000000ULL);
        FoundMerged = true;
      }
    }
    CHECK(FoundMerged);
    CHECK(AddressSpace.MapBacking(0x50001000ULL, 0x70000000ULL, 4096ULL, WasmGuestAddressSpace::Read, true) == 0);
    CHECK(AddressSpace.Unmap(0x50000000ULL, 4096ULL * 4) == 0);

    // SetDontFork / SetWipeOnFork splitting a LazyUnbacked region preserves HostBase == 0,
    // and PrepareMappings accepts LazyUnbacked at non-zero Base.
    WasmGuestAddressSpace::Mapping LazyMap {};
    LazyMap.Base = 0x80000000ULL;
    LazyMap.Length = 4096ULL * 3;
    LazyMap.Protection = 0;
    LazyMap.MaximumProtection = WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write;
    LazyMap.LazyUnbacked = true;
    WasmGuestAddressSpace::PreparedMappings Prepared;
    CHECK(AddressSpace.PrepareMappings(std::span<const WasmGuestAddressSpace::Mapping>(&LazyMap, 1), Prepared) == 0);
    CHECK(AddressSpace.PublishMappings(std::move(Prepared)) == 0);
    CHECK(AddressSpace.SetDontFork(0x80001000ULL, 4096ULL, true) == 0);
    CHECK(AddressSpace.CaptureMappings(Captured) == 0);
    for (const auto& Entry : Captured) {
      if (Entry.Base >= 0x80000000ULL && Entry.Base < 0x80003000ULL) {
        CHECK(Entry.LazyUnbacked);
        CHECK(Entry.BackingBase.value_or(0) == 0);
      }
    }
    CHECK(AddressSpace.Protect(0x80001000ULL, 4096ULL, WasmGuestAddressSpace::Read) == 0);
    CHECK(AddressSpace.Unmap(0x80000000ULL, 4096ULL * 3) == 0);
  }

  {
    std::string TestFile(__FILE__);
    const std::size_t Pos = TestFile.rfind("unittests/");
    CHECK(Pos != std::string::npos);
    const std::string Root = TestFile.substr(0, Pos);
    const auto ReadFileStr = [](const std::string& Path) {
      FILE* FP = std::fopen(Path.c_str(), "rb");
      CHECK(FP != nullptr);
      std::string Out;
      char Buf[4096];
      while (std::size_t N = std::fread(Buf, 1, sizeof(Buf), FP)) {
        Out.append(Buf, N);
      }
      std::fclose(FP);
      return Out;
    };

    const std::string MapFileSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/SoftwareMapFile.cpp");
    CHECK(MapFileSrc.find("if (FD < 0) {\n    return ErrorResult(EBADF);\n  }") != std::string::npos);
    CHECK(MapFileSrc.find("if (Offset < 0 || (static_cast<std::uint64_t>(Offset) & (GuestPageSize - 1)) != 0)") != std::string::npos);
    CHECK(MapFileSrc.find("if ((Fixed || NoReplace) && (Address & (GuestPageSize - 1)) != 0)") != std::string::npos);

    const std::string GuestMemorySrc = ReadFileStr(Root + "Source/Interface/Core/Runtime/GuestMemory.cpp");
    CHECK(GuestMemorySrc.find("std::numeric_limits<uint64_t>::max() - Address") != std::string::npos);
    CHECK(GuestMemorySrc.find("sysconf") == std::string::npos);

    const std::string CpuFeaturesSrc = ReadFileStr(Root + "Source/Interface/Core/Helpers/CPUFeatures.cpp");
    CHECK(CpuFeaturesSrc.find("errno = 0;") != std::string::npos);
    CHECK(CpuFeaturesSrc.find("sysconf") == std::string::npos);

    const std::string AddrSpaceSrc = ReadFileStr(Root + "Source/Interface/Core/Runtime/GuestAddressSpace.cpp");
    CHECK(AddrSpaceSrc.find("*Region.BackingBase == 0 || *Region.BackingBase > MaxAddress || CopyLength > MaxAddress - *Region.BackingBase") !=
          std::string::npos);
    CHECK(AddrSpaceSrc.find("sysconf") == std::string::npos);

    const std::string AnonMapSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/AnonymousMapping.cpp");
    CHECK(AnonMapSrc.find("sysconf") == std::string::npos);

    // Wave 331 checks: ProcessorInfo, InstructionFetch, ClassicBPF, Random, HostFeatures.
    const std::string ProcInfoSrc = ReadFileStr(Root + "Source/Interface/Core/Helpers/ProcessorInfo.cpp");
    CHECK(ProcInfoSrc.find("errno = 0;") != std::string::npos);
    CHECK(ProcInfoSrc.find("const int Error = errno != 0 ? errno : EIO;") != std::string::npos);

    const std::string InstrFetchSrc = ReadFileStr(Root + "Source/Interface/Core/Helpers/InstructionFetch.cpp");
    CHECK(InstrFetchSrc.find("Translation.Length > Remaining") != std::string::npos);
    CHECK(InstrFetchSrc.find("if (GuestAddress == 0) {\n    *FaultAddress = 0;\n    return false;\n  }") != std::string::npos);
    CHECK(InstrFetchSrc.find("Length - 1 > std::numeric_limits<uint64_t>::max() - Address") != std::string::npos);

    const std::string BpfSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/ClassicBPF.cpp");
    CHECK(BpfSrc.find("Filter.empty() || Filter.size() > MaxInstructions") != std::string::npos);
    CHECK(BpfSrc.find("Inst.k <= sizeof(seccomp_data) - sizeof(std::uint32_t)") != std::string::npos);

    const std::string RandomSrc = ReadFileStr(Root + "Source/Interface/Core/Helpers/Random.cpp");
    CHECK(RandomSrc.find("Result == static_cast<long>(sizeof(Value))") != std::string::npos);

    const std::string HostFeatSrc = ReadFileStr(Root + "Source/Common/HostFeatures.cpp");
    CHECK(HostFeatSrc.find("ApplyWasmHostFeatures") != std::string::npos);
  }

  // Wave 367: 32-bit WoW64 400 MiB+ large-file VA placement (< 4 GiB) backed by 64-bit HostBase (> 4 GiB).
  {
    WasmGuestAddressSpace AddressSpace;
    constexpr uint64_t Guest32Limit = 1ULL << 32;
    constexpr uint64_t ArchiveSize = 420ULL * 1024ULL * 1024ULL;
    constexpr uint64_t HighHostBase = 0x2'0000'0000ULL;

    const auto GuestBase = FEX::HLE::FindFreeWasmGuestRange(AddressSpace, 0, ArchiveSize, Guest32Limit);
    CHECK(GuestBase.has_value());
    CHECK(*GuestBase >= 4096ULL);
    CHECK(*GuestBase + ArchiveSize <= Guest32Limit);

    WasmGuestAddressSpace::PreparedMappings Prepared;
    CHECK(AddressSpace.PrepareMapBacking(*GuestBase, HighHostBase, ArchiveSize, WasmGuestAddressSpace::Read, false, Prepared) == 0);
    CHECK(AddressSpace.PublishMappings(std::move(Prepared)) == 0);

    WasmGuestMemoryGuard Guard;
    const auto TailRead = AddressSpace.TranslateReadLocked(*GuestBase + ArchiveSize - 4096ULL, 4096ULL, Guard);
    CHECK(TailRead.Kind == WasmGuestAddressSpace::CheckKind::None);
    CHECK(TailRead.HostAddress == HighHostBase + ArchiveSize - 4096ULL);
    CHECK(TailRead.Length == 4096ULL);
  }

  // Software MTRACK: R-X zero overhead, RWX 32-bit/64-bit write-protection, generation check, and shared aliases.
  {
    using FEXCore::CPU::GlobalGuestMemorySeq;
    using FEXCore::CPU::WasmGuestMemoryReadGuard;
    WasmGuestAddressSpace AddressSpace;
    constexpr uint64_t RxPage = 0x0040'0000ULL;
    constexpr uint64_t RwxLowPage = 0x0050'0000ULL;
    constexpr uint64_t RwxHighPage = 0x0000'0002'0000'0000ULL;
    constexpr uint64_t DataLowPage = 0x0050'1000ULL;
    constexpr uint64_t SharedExecAlias = 0x0060'0000ULL;
    constexpr uint64_t SharedWriteAlias = 0x0061'0000ULL;

    std::vector<WasmGuestAddressSpace::Mapping> Mappings {
      {RxPage, 4096ULL, WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Execute, 0x1000'0000ULL},
      {RwxLowPage, 4096ULL, WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write | WasmGuestAddressSpace::Execute, 0x1001'0000ULL},
      {DataLowPage, 4096ULL, WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write, 0x1001'1000ULL},
      {SharedExecAlias, 4096ULL, WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Execute, 0x1003'0000ULL, {}, false,
       WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write | WasmGuestAddressSpace::Execute, true},
      {SharedWriteAlias, 4096ULL, WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write, 0x1003'0000ULL, {}, false,
       WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write | WasmGuestAddressSpace::Execute, true},
      {RwxHighPage, 4096ULL, WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write | WasmGuestAddressSpace::Execute, 0x1002'0000ULL},
    };
    CHECK(AddressSpace.ReplaceMappings(Mappings) == 0);

    // 1. Read-only R-X page does not trigger tracking or epoch bumps.
    const uint64_t Gen0 = AddressSpace.GetCodeWriteGeneration();
    const uint64_t Seq0 = GlobalGuestMemorySeq.load(std::memory_order_acquire);
    const uint64_t RxPages[] = {RxPage};
    CHECK(AddressSpace.MarkCodePagesAndCheckGeneration(RxPages, Gen0));
    CHECK(AddressSpace.GetTrackedCodePageCountFast() == 0);
    CHECK(GlobalGuestMemorySeq.load(std::memory_order_acquire) == Seq0);

    // 2. Generation mismatch aborts marking.
    const uint64_t RwxLowPages[] = {RwxLowPage};
    CHECK(!AddressSpace.MarkCodePagesAndCheckGeneration(RwxLowPages, Gen0 - 1));
    CHECK(AddressSpace.GetTrackedCodePageCountFast() == 0);

    // 3. Writable 32-bit RWX page clears FlatWritePages, masks fast-path Write, and forces write tracking.
    auto* FlatWP = AddressSpace.GetOrCreateFlatWritePages();
    CHECK(FlatWP != nullptr);
    FlatWP[RwxLowPage >> 12].store(0x1001'0000ULL, std::memory_order_release);
    CHECK(AddressSpace.MarkCodePagesAndCheckGeneration(RwxLowPages, Gen0));
    CHECK(AddressSpace.GetTrackedCodePageCountFast() == 1);
    CHECK(FlatWP[RwxLowPage >> 12].load(std::memory_order_acquire) == 0);
    const uint64_t SeqAfterFirstMark = GlobalGuestMemorySeq.load(std::memory_order_acquire);
    CHECK(SeqAfterFirstMark == Seq0 + 2);
    // Re-marking an already tracked page does not bump epoch again.
    CHECK(AddressSpace.MarkCodePagesAndCheckGeneration(RwxLowPages, Gen0));
    CHECK(GlobalGuestMemorySeq.load(std::memory_order_acquire) == SeqAfterFirstMark);

    {
      FEXCore::CPU::WasmGuestMemoryReadGuard ReadGuard;
      const auto Info = AddressSpace.TryGetFastPathPageLocked(RwxLowPage, ReadGuard);
      CHECK(Info.has_value());
      CHECK((Info->Perms & WasmGuestAddressSpace::Read) != 0);
      CHECK((Info->Perms & WasmGuestAddressSpace::Write) == 0);

      const auto TrWrite = AddressSpace.TranslateWriteLocked(RwxLowPage + 16, 4, ReadGuard);
      CHECK(TrWrite.Kind == WasmGuestAddressSpace::CheckKind::None);
      CHECK(TrWrite.RequiresWriteTracking);

      // Adjacent non-code page stays fast-path writable.
      const auto DataInfo = AddressSpace.TryGetFastPathPageLocked(DataLowPage, ReadGuard);
      CHECK(DataInfo.has_value());
      CHECK((DataInfo->Perms & WasmGuestAddressSpace::Write) != 0);
      const auto TrData = AddressSpace.TranslateWriteLocked(DataLowPage + 16, 4, ReadGuard);
      CHECK(TrData.Kind == WasmGuestAddressSpace::CheckKind::None);
      CHECK(!TrData.RequiresWriteTracking);

      // Cross-page write overlapping tracked code page + data page detects the tracked page.
      CHECK(AddressSpace.HasTrackedCodePageInRangeLocked(RwxLowPage + 4094, 4));
    }

    // 4. Consuming write clears tracking, bumps CodeWriteGeneration, and restores fast-path Write.
    {
      std::array<WasmGuestAddressSpace::SmcInvalidationRange, 8> Ranges {};
      bool Overflowed = false;
      WasmGuestMemoryGuard Guard;
      const size_t Count = AddressSpace.ConsumeTrackedCodePagesLocked(RwxLowPage + 4094, 4, Ranges, Overflowed, Guard);
      CHECK(!Overflowed);
      CHECK(Count == 1);
      CHECK(Ranges[0].Base == RwxLowPage);
      CHECK(Ranges[0].Length == 4096ULL);
      CHECK(AddressSpace.GetTrackedCodePageCountFast() == 0);
      CHECK(AddressSpace.GetCodeWriteGeneration() == Gen0 + 1);

      const auto Info = AddressSpace.TryGetFastPathPageLocked(RwxLowPage, Guard);
      CHECK(Info.has_value());
      CHECK((Info->Perms & WasmGuestAddressSpace::Write) != 0);
      const auto TrWrite = AddressSpace.TranslateWriteLocked(RwxLowPage + 16, 4, Guard);
      CHECK(!TrWrite.RequiresWriteTracking);
    }

    // 5. 64-bit (>= 4 GiB) RWX page tracking and consumption.
    const uint64_t Gen1 = AddressSpace.GetCodeWriteGeneration();
    const uint64_t RwxHighPages[] = {RwxHighPage};
    CHECK(AddressSpace.MarkCodePagesAndCheckGeneration(RwxHighPages, Gen1));
    CHECK(AddressSpace.GetTrackedCodePageCountFast() == 1);
    {
      FEXCore::CPU::WasmGuestMemoryReadGuard ReadGuard;
      const auto Info = AddressSpace.TryGetFastPathPageLocked(RwxHighPage, ReadGuard);
      CHECK(Info.has_value());
      CHECK((Info->Perms & WasmGuestAddressSpace::Write) == 0);
      const auto TrWrite = AddressSpace.TranslateWriteLocked(RwxHighPage + 8, 8, ReadGuard);
      CHECK(TrWrite.RequiresWriteTracking);
    }
    {
      std::array<WasmGuestAddressSpace::SmcInvalidationRange, 8> Ranges {};
      bool Overflowed = false;
      WasmGuestMemoryGuard Guard;
      const size_t Count = AddressSpace.ConsumeTrackedCodePagesLocked(RwxHighPage + 8, 8, Ranges, Overflowed, Guard);
      CHECK(!Overflowed);
      CHECK(Count == 1);
      CHECK(Ranges[0].Base == RwxHighPage);
      CHECK(AddressSpace.GetTrackedCodePageCountFast() == 0);
    }

    // 6. Shared R-X alias automatically tracks writable shared mirror and invalidates both on write.
    const uint64_t Gen2 = AddressSpace.GetCodeWriteGeneration();
    const uint64_t SharedExecPages[] = {SharedExecAlias};
    CHECK(AddressSpace.MarkCodePagesAndCheckGeneration(SharedExecPages, Gen2));
    CHECK(AddressSpace.GetTrackedCodePageCountFast() == 1);
    {
      FEXCore::CPU::WasmGuestMemoryReadGuard ReadGuard;
      CHECK(AddressSpace.IsTrackedCodePageLocked(SharedWriteAlias));
      CHECK(!AddressSpace.IsTrackedCodePageLocked(SharedExecAlias));
      const auto Info = AddressSpace.TryGetFastPathPageLocked(SharedWriteAlias, ReadGuard);
      CHECK(Info.has_value());
      CHECK((Info->Perms & WasmGuestAddressSpace::Write) == 0);
    }
    {
      std::array<WasmGuestAddressSpace::SmcInvalidationRange, 8> Ranges {};
      bool Overflowed = false;
      WasmGuestMemoryGuard Guard;
      const size_t Count = AddressSpace.ConsumeTrackedCodePagesLocked(SharedWriteAlias + 32, 4, Ranges, Overflowed, Guard);
      CHECK(!Overflowed);
      CHECK(Count == 2);
      const bool HasWrite = (Ranges[0].Base == SharedWriteAlias || Ranges[1].Base == SharedWriteAlias);
      const bool HasExec = (Ranges[0].Base == SharedExecAlias || Ranges[1].Base == SharedExecAlias);
      CHECK(HasWrite && HasExec);
      CHECK(AddressSpace.GetTrackedCodePageCountFast() == 0);
    }
  }

  // 7. NeedsCacheInvalidation must invalidate FlatWritePages and bump GlobalGuestMemoryEpoch
  //    when write-tracking metadata (e.g. PrivateFileState) changes at the same HostBase.
  {
    using FEXCore::CPU::WasmGuestBacking;
    std::FILE* TempFile = std::tmpfile();
    CHECK(TempFile != nullptr);
    const int TempFD = ::fileno(TempFile);
    CHECK(TempFD >= 0);
    CHECK(::ftruncate(TempFD, 4096) == 0);
    auto FileMap = WasmGuestBacking::MapFile(TempFD, 0, 4096, /*Shared=*/false, /*WritableShared=*/false);
    std::fclose(TempFile);
    CHECK(FileMap.has_value());
    CHECK(FileMap->Backing != nullptr);
    CHECK(FileMap->FileSource != nullptr);
    CHECK(FileMap->PrivateFileState != nullptr);

    constexpr uint64_t TrackedPage = 0x20000ULL;
    const uint64_t SameHostBase = FileMap->Backing->HostBase() + FileMap->DataOffset;
    WasmGuestAddressSpace TrackingAS;

    WasmGuestAddressSpace::Mapping Untracked {};
    Untracked.Base = TrackedPage;
    Untracked.Length = 4096ULL;
    Untracked.Protection = WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write;
    Untracked.BackingBase = SameHostBase;
    Untracked.BackingOwner = FileMap->Backing;
    CHECK(TrackingAS.ReplaceMappings({&Untracked, 1}) == 0);

    auto* FlatWP = TrackingAS.GetOrCreateFlatWritePages();
    CHECK(FlatWP != nullptr);
    FlatWP[TrackedPage >> 12].store(0x2002'0000ULL, std::memory_order_release);
    const uint64_t EpochBefore = FEXCore::CPU::GlobalGuestMemoryEpoch.load(std::memory_order_acquire);

    WasmGuestAddressSpace::Mapping Tracked = Untracked;
    Tracked.FileSource = FileMap->FileSource;
    Tracked.FileOffset = FileMap->FileOffset;
    Tracked.PrivateFileState = FileMap->PrivateFileState;
    Tracked.PrivateFileImageOffset = 0;

    WasmGuestAddressSpace::PreparedMappings Prepared;
    CHECK(TrackingAS.PrepareCurrentOverlays({&Tracked, 1}, /*EnablePermissions=*/true, Prepared) == 0);
    CHECK(TrackingAS.PublishMappings(std::move(Prepared)) == 0);

    CHECK(FlatWP[TrackedPage >> 12].load(std::memory_order_acquire) == 0);
    CHECK(FEXCore::CPU::GlobalGuestMemoryEpoch.load(std::memory_order_acquire) > EpochBefore);
    {
      FEXCore::CPU::WasmGuestMemoryReadGuard ReadGuard;
      const auto TrWrite = TrackingAS.TranslateWriteLocked(TrackedPage + 16, 4, ReadGuard);
      CHECK(TrWrite.Kind == WasmGuestAddressSpace::CheckKind::None);
      CHECK(TrWrite.RequiresWriteTracking);
    }
  }

  // Regression: TranslateLockedInternal(UINT64_MAX, 1) must not wrap End=Addr+1
  // to 0 and falsely hit a cached lower region in g_LastMappingCache.
  {
    WasmGuestAddressSpace WrapAS;
    auto Backing = FEXCore::CPU::WasmGuestBacking::Allocate(4096);
    CHECK(static_cast<bool>(Backing));
    WasmGuestAddressSpace::Mapping M {};
    M.Base = 0x10000;
    M.Length = 4096;
    M.Protection = WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write;
    M.MaximumProtection = M.Protection;
    M.BackingBase = Backing->HostBase();
    M.BackingOwner = Backing;
    CHECK(WrapAS.ReplaceMappings({&M, 1}) == 0);
    FEXCore::CPU::WasmGuestMemoryReadGuard ReadGuard;
    const auto Warm = WrapAS.TranslateReadLocked(0x10010, 4, ReadGuard);
    CHECK(Warm.Kind == WasmGuestAddressSpace::CheckKind::None);
    const uint64_t MaxAddr = std::numeric_limits<uint64_t>::max();
    const auto WrapRead = WrapAS.TranslateReadLocked(MaxAddr, 1, ReadGuard);
    CHECK(WrapRead.Kind == WasmGuestAddressSpace::CheckKind::Unmapped);
    CHECK(WrapRead.HostAddress == 0);
    const auto WrapWrite = WrapAS.TranslateWriteLocked(MaxAddr, 1, ReadGuard);
    CHECK(WrapWrite.Kind == WasmGuestAddressSpace::CheckKind::Unmapped);
    CHECK(WrapWrite.HostAddress == 0);
  }

  // Regression: PrepareOverlayMappings must not merge a LazyUnbacked base region
  // with an adjacent backed region whose HostBase equals PreviousHostEnd, must
  // merge two adjacent compatible LazyUnbacked regions, and must reject invalid
  // LazyUnbacked base entries matching MapSnapshot's invariants.
  {
    WasmGuestAddressSpace MergeAS;
    WasmGuestAddressSpace::Mapping Lazy {};
    Lazy.Base = 0x10000;
    Lazy.Length = 0x1000;
    Lazy.Protection = 0;
    Lazy.MaximumProtection = WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write;
    Lazy.LazyUnbacked = true;

    WasmGuestAddressSpace::Mapping Backed {};
    Backed.Base = 0x11000;
    Backed.Length = 0x1000;
    Backed.Protection = 0;
    Backed.MaximumProtection = WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write;
    Backed.BackingBase = 0x1000;
    Backed.LazyUnbacked = false;

    const WasmGuestAddressSpace::Mapping Mixed[2] {Lazy, Backed};
    WasmGuestAddressSpace::PreparedMappings PrepMixed;
    CHECK(MergeAS.PrepareOverlayMappings(Mixed, {}, PrepMixed) == 0);
    CHECK(MergeAS.PublishMappings(std::move(PrepMixed)) == 0);
    std::vector<WasmGuestAddressSpace::Mapping> Out;
    CHECK(MergeAS.CaptureMappings(Out) == 0);
    CHECK(Out.size() == 2);
    CHECK(Out[0].Base == 0x10000 && Out[0].Length == 0x1000 && Out[0].LazyUnbacked && !Out[0].BackingBase.has_value());
    CHECK(Out[1].Base == 0x11000 && Out[1].Length == 0x1000 && !Out[1].LazyUnbacked && Out[1].BackingBase == 0x1000);

    WasmGuestAddressSpace::Mapping Lazy2 = Lazy;
    Lazy2.Base = 0x11000;
    const WasmGuestAddressSpace::Mapping PairLazy[2] {Lazy, Lazy2};
    WasmGuestAddressSpace::PreparedMappings PrepLazy;
    CHECK(MergeAS.PrepareOverlayMappings(PairLazy, {}, PrepLazy) == 0);
    CHECK(MergeAS.PublishMappings(std::move(PrepLazy)) == 0);
    CHECK(MergeAS.CaptureMappings(Out) == 0);
    CHECK(Out.size() == 1 && Out[0].Base == 0x10000 && Out[0].Length == 0x2000 && Out[0].LazyUnbacked);

    WasmGuestAddressSpace::Mapping SharedLazy = Lazy;
    SharedLazy.Shared = true;
    WasmGuestAddressSpace::PreparedMappings PrepBad;
    CHECK(MergeAS.PrepareOverlayMappings({&SharedLazy, 1}, {}, PrepBad) == -EINVAL);

    WasmGuestAddressSpace::Mapping BadBase = Lazy;
    BadBase.BackingBase = 0x1000;
    CHECK(MergeAS.PrepareOverlayMappings({&BadBase, 1}, {}, PrepBad) == -EINVAL);

    // Pre-existing PrepareMappings contract (e.g. borrowed fork snapshots) allows
    // unbacked LazyUnbacked base entries carrying recorded protection bits.
    WasmGuestAddressSpace::Mapping ProtLazy = Lazy;
    ProtLazy.Protection = WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write;
    CHECK(MergeAS.PrepareOverlayMappings({&ProtLazy, 1}, {}, PrepBad) == 0);
  }

  return 0;
}
