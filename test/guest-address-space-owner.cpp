// SPDX-License-Identifier: MIT
// Standalone host check:
// c++ -std=c++20 -ISource -IExternal/FEX/FEXCore/include \
//   test/guest-address-space-owner.cpp Source/Interface/Core/Runtime/GuestAddressSpace.cpp \
//   -o /tmp/guest-address-space-owner && /tmp/guest-address-space-owner
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestBacking.h"

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <memory>
#include <span>
#include <unistd.h>
#include <vector>

namespace {
constexpr uint64_t GuestBase = 0x40000000;
constexpr uint64_t PageSize = 4096;
constexpr uint32_t Protection = FEXCore::CPU::WasmGuestAddressSpace::Read | FEXCore::CPU::WasmGuestAddressSpace::Write;
thread_local uint32_t GuestMemoryGuardDepth {};

struct Lifetime final {
  uint32_t Destructions {};
  bool DestroyedUnderGuard {};
};

int Fail(int Code, const char* Message) {
  std::fprintf(stderr, "FAIL %d: %s\n", Code, Message);
  return Code;
}

std::shared_ptr<void> MakeOwnedBacking(size_t Size, Lifetime& State) {
  auto* Backing = new std::byte[Size];
  return {Backing, [&State](void* Pointer) noexcept {
            ++State.Destructions;
            State.DestroyedUnderGuard |= GuestMemoryGuardDepth != 0;
            delete[] static_cast<std::byte*>(Pointer);
          }};
}

#define REQUIRE(Condition, Code, Message) \
  do { \
    if (!(Condition)) { \
      return Fail((Code), (Message)); \
    } \
  } while (false)

FEXCore::CPU::WasmGuestAddressSpace::TranslationResult Translate(FEXCore::CPU::WasmGuestAddressSpace& AddressSpace,
                                                                  uint64_t Address, uint64_t Length) {
  FEXCore::CPU::WasmGuestMemoryGuard Guard;
  return AddressSpace.TranslateLocked(Address, Length, FEXCore::CPU::WasmGuestAddressSpace::Read, Guard);
}
} // namespace

// This test is single-threaded and supplies the guard's link symbols without
// bringing the full runtime memory implementation into the standalone check.
namespace FEXCore::CPU {
WasmGuestMemoryGuard::WasmGuestMemoryGuard() noexcept {
  ++GuestMemoryGuardDepth;
}

WasmGuestMemoryGuard::~WasmGuestMemoryGuard() {
  --GuestMemoryGuardDepth;
}
} // namespace FEXCore::CPU

int main() {
  using FEXCore::CPU::WasmGuestAddressSpace;

  Lifetime BackingLifetime;
  std::shared_ptr<void> FirstOwner = MakeOwnedBacking(PageSize * 3, BackingLifetime);
  auto* Backing = static_cast<std::byte*>(FirstOwner.get());
  const uint64_t HostBase = reinterpret_cast<std::uintptr_t>(Backing);
  std::shared_ptr<void> SecondPageOwner {FirstOwner, Backing + PageSize};
  std::shared_ptr<void> ThirdPageOwner {FirstOwner, Backing + PageSize * 2};

  WasmGuestAddressSpace AddressSpace;
  REQUIRE(AddressSpace.MapBacking(GuestBase, HostBase, PageSize, Protection, false, FirstOwner) == 0, 10,
          "direct MapBacking with owner failed");

  WasmGuestAddressSpace::PreparedMappings PreparedSecondAndThird;
  REQUIRE(AddressSpace.PrepareMapBacking(GuestBase + PageSize, HostBase + PageSize, PageSize * 2, Protection, false,
                                         PreparedSecondAndThird, SecondPageOwner) == 0,
          11, "prepared MapBacking with owner failed");
  REQUIRE(AddressSpace.PublishMappings(std::move(PreparedSecondAndThird)) == 0, 12, "prepared backing publish failed");
  auto Translation = Translate(AddressSpace, GuestBase, PageSize * 3);
  REQUIRE(Translation.Kind == WasmGuestAddressSpace::CheckKind::None && Translation.HostAddress == HostBase &&
            Translation.Length == PageSize * 3,
          13, "adjacent mappings with one ownership control block did not merge");

  // The full-snapshot API must also carry owners and merge aliases sharing a
  // control block even when their stored get() pointers differ.
  std::array<WasmGuestAddressSpace::Mapping, 3> FullMappings {{
    {GuestBase, PageSize, Protection, HostBase, FirstOwner},
    {GuestBase + PageSize, PageSize, Protection, HostBase + PageSize, SecondPageOwner},
    {GuestBase + PageSize * 2, PageSize, Protection, HostBase + PageSize * 2, ThirdPageOwner},
  }};
  WasmGuestAddressSpace::PreparedMappings FullPrepared;
  REQUIRE(AddressSpace.PrepareMappings(FullMappings, FullPrepared) == 0, 14, "PrepareMappings with owners failed");
  REQUIRE(AddressSpace.PublishMappings(std::move(FullPrepared)) == 0, 15, "full owner snapshot publish failed");
  Translation = Translate(AddressSpace, GuestBase, PageSize * 3);
  REQUIRE(Translation.Kind == WasmGuestAddressSpace::CheckKind::None && Translation.Length == PageSize * 3, 16,
          "full prepared snapshot failed to merge same-control-block owners");

  WasmGuestAddressSpace::PreparedMappings HeldSnapshot;
  REQUIRE(AddressSpace.PrepareProtect(GuestBase + PageSize, PageSize, WasmGuestAddressSpace::Read, HeldSnapshot) == 0, 17,
          "could not prepare split snapshot");
  REQUIRE(AddressSpace.Protect(GuestBase + PageSize, PageSize, WasmGuestAddressSpace::Read) == 0, 18,
          "protect split failed");
  Translation = Translate(AddressSpace, GuestBase, PageSize * 3);
  REQUIRE(Translation.Kind == WasmGuestAddressSpace::CheckKind::None && Translation.Length == PageSize,
          19, "protect did not split the mapped region");
  REQUIRE(AddressSpace.Protect(GuestBase + PageSize, PageSize, Protection) == 0, 20, "protect restore failed");
  Translation = Translate(AddressSpace, GuestBase, PageSize * 3);
  REQUIRE(Translation.Kind == WasmGuestAddressSpace::CheckKind::None && Translation.Length == PageSize * 3,
          21, "split regions with the same owner did not merge after protection restore");

  Lifetime FailedLifetime;
  std::shared_ptr<void> FailedOwner = MakeOwnedBacking(PageSize, FailedLifetime);
  auto* FailedBacking = static_cast<std::byte*>(FailedOwner.get());
  WasmGuestAddressSpace::PreparedMappings FailedPrepared;
  REQUIRE(AddressSpace.PrepareMapBacking(GuestBase, reinterpret_cast<std::uintptr_t>(FailedBacking), PageSize, Protection,
                                         false, FailedPrepared, FailedOwner) == -EEXIST,
          22, "overlapping non-replacing mapping did not fail transactionally");
  FailedOwner.reset();
  REQUIRE(FailedLifetime.Destructions == 1 && !FailedLifetime.DestroyedUnderGuard, 23,
          "failed transaction retained its new owner or released it under the guard");
  Translation = Translate(AddressSpace, GuestBase, PageSize * 3);
  REQUIRE(Translation.Kind == WasmGuestAddressSpace::CheckKind::None && Translation.Length == PageSize * 3, 24,
          "failed mapping transaction changed the published backing map");

  FullMappings = {};
  FirstOwner.reset();
  SecondPageOwner.reset();
  ThirdPageOwner.reset();
  REQUIRE(BackingLifetime.Destructions == 0, 25, "published regions lost their backing owner");
  REQUIRE(AddressSpace.Unmap(GuestBase, PageSize) == 0, 26, "left split unmap failed");
  REQUIRE(AddressSpace.Unmap(GuestBase + PageSize * 2, PageSize) == 0, 27, "right split unmap failed");
  REQUIRE(BackingLifetime.Destructions == 0, 28, "unmapping split edges released backing still held by the middle");
  REQUIRE(AddressSpace.Unmap(GuestBase + PageSize, PageSize) == 0, 29, "middle split unmap failed");
  REQUIRE(BackingLifetime.Destructions == 0, 30, "prepared old snapshot did not retain its backing owner");
  HeldSnapshot = WasmGuestAddressSpace::PreparedMappings {};
  REQUIRE(BackingLifetime.Destructions == 1 && !BackingLifetime.DestroyedUnderGuard, 31,
          "last prepared snapshot did not release its owner outside the guard");

  // Base mappings and ordered overlays form one candidate snapshot. Invalid
  // overlay preparation must preserve both the prior Prepared value and the
  // currently published (still empty) address space.
  Lifetime OverlayBaseLifetime;
  Lifetime InvalidOverlayLifetime;
  Lifetime ReplacedOverlayLifetime;
  Lifetime FinalOverlayLifetime;
  std::shared_ptr<void> OverlayBaseOwner = MakeOwnedBacking(PageSize * 3, OverlayBaseLifetime);
  std::shared_ptr<void> InvalidOverlayOwner = MakeOwnedBacking(PageSize, InvalidOverlayLifetime);
  std::shared_ptr<void> ReplacedOverlayOwner = MakeOwnedBacking(PageSize, ReplacedOverlayLifetime);
  std::shared_ptr<void> FinalOverlayOwner = MakeOwnedBacking(PageSize, FinalOverlayLifetime);
  const uint64_t OverlayBaseHost = reinterpret_cast<std::uintptr_t>(OverlayBaseOwner.get());
  const uint64_t ReplacedOverlayHost = reinterpret_cast<std::uintptr_t>(ReplacedOverlayOwner.get());
  const uint64_t FinalOverlayHost = reinterpret_cast<std::uintptr_t>(FinalOverlayOwner.get());
  std::array<WasmGuestAddressSpace::Mapping, 1> OverlayBaseMappings {{
    {GuestBase, PageSize * 3, Protection, OverlayBaseHost, OverlayBaseOwner},
  }};
  WasmGuestAddressSpace OverlaySpace;
  WasmGuestAddressSpace::PreparedMappings PreservedPrepared;
  REQUIRE(OverlaySpace.PrepareMappings(OverlayBaseMappings, PreservedPrepared) == 0, 37,
          "preparing base mappings for overlay transaction failed");
  std::array<WasmGuestAddressSpace::Mapping, 1> InvalidOverlays {{
    {GuestBase + PageSize, 0, Protection, reinterpret_cast<std::uintptr_t>(InvalidOverlayOwner.get()), InvalidOverlayOwner},
  }};
  REQUIRE(OverlaySpace.PrepareOverlayMappings(OverlayBaseMappings, InvalidOverlays, PreservedPrepared) == -EINVAL, 38,
          "invalid overlay transaction unexpectedly succeeded");
  InvalidOverlays = {};
  InvalidOverlayOwner.reset();
  REQUIRE(InvalidOverlayLifetime.Destructions == 1 && !InvalidOverlayLifetime.DestroyedUnderGuard, 39,
          "failed overlay retained its owner or released it under the guard");
  Translation = Translate(OverlaySpace, GuestBase, PageSize);
  REQUIRE(Translation.Kind == WasmGuestAddressSpace::CheckKind::Unmapped, 40,
          "failed overlay preparation published mappings prematurely");
  REQUIRE(OverlaySpace.PublishMappings(std::move(PreservedPrepared)) == 0, 41,
          "failed overlay preparation changed the prior Prepared value");
  Translation = Translate(OverlaySpace, GuestBase, PageSize * 3);
  REQUIRE(Translation.Kind == WasmGuestAddressSpace::CheckKind::None && Translation.HostAddress == OverlayBaseHost &&
            Translation.Length == PageSize * 3,
          42, "preserved prepared base snapshot was not published intact");

  std::array<WasmGuestAddressSpace::Mapping, 2> OrderedOverlays {{
    {GuestBase + PageSize, PageSize, WasmGuestAddressSpace::Read, ReplacedOverlayHost, ReplacedOverlayOwner},
    {GuestBase + PageSize, PageSize, Protection, FinalOverlayHost, FinalOverlayOwner},
  }};
  WasmGuestAddressSpace::PreparedMappings OverlayPrepared;
  REQUIRE(OverlaySpace.PrepareOverlayMappings(OverlayBaseMappings, OrderedOverlays, OverlayPrepared) == 0, 43,
          "ordered overlay preparation failed");
  REQUIRE(OverlaySpace.PublishMappings(std::move(OverlayPrepared)) == 0, 44, "ordered overlay publish failed");
  OrderedOverlays = {};
  ReplacedOverlayOwner.reset();
  REQUIRE(ReplacedOverlayLifetime.Destructions == 1 && !ReplacedOverlayLifetime.DestroyedUnderGuard, 45,
          "later overlay failed to replace the earlier overlay owner");
  Translation = Translate(OverlaySpace, GuestBase, PageSize);
  REQUIRE(Translation.Kind == WasmGuestAddressSpace::CheckKind::None && Translation.HostAddress == OverlayBaseHost &&
            Translation.Length == PageSize,
          46, "overlay changed the left base mapping");
  Translation = Translate(OverlaySpace, GuestBase + PageSize, PageSize);
  REQUIRE(Translation.Kind == WasmGuestAddressSpace::CheckKind::None && Translation.HostAddress == FinalOverlayHost &&
            Translation.Length == PageSize,
          47, "overlays were not applied in input order");
  Translation = Translate(OverlaySpace, GuestBase + PageSize * 2, PageSize);
  REQUIRE(Translation.Kind == WasmGuestAddressSpace::CheckKind::None && Translation.HostAddress == OverlayBaseHost + PageSize * 2 &&
            Translation.Length == PageSize,
          48, "overlay changed the right base mapping");
  {
    FEXCore::CPU::WasmGuestMemoryGuard Guard;
    REQUIRE(OverlaySpace.CheckLocked(GuestBase + PageSize, 1, WasmGuestAddressSpace::Write, Guard).Kind ==
              WasmGuestAddressSpace::CheckKind::None,
            49, "later overlay protection was not applied");
  }

  Lifetime CurrentOverlayLifetime;
  Lifetime InvalidCurrentOverlayLifetime;
  std::shared_ptr<void> CurrentOverlayOwner = MakeOwnedBacking(PageSize, CurrentOverlayLifetime);
  std::shared_ptr<void> InvalidCurrentOverlayOwner = MakeOwnedBacking(PageSize, InvalidCurrentOverlayLifetime);
  const uint64_t CurrentOverlayHost = reinterpret_cast<std::uintptr_t>(CurrentOverlayOwner.get());
  std::array<WasmGuestAddressSpace::Mapping, 1> CurrentOverlays {{
    {GuestBase, PageSize, Protection, CurrentOverlayHost, CurrentOverlayOwner},
  }};
  WasmGuestAddressSpace::PreparedMappings CurrentPrepared;
  REQUIRE(OverlaySpace.PrepareCurrentOverlays(CurrentOverlays, false, CurrentPrepared) == 0, 52,
          "preparing overlays over the current snapshot failed");
  std::array<WasmGuestAddressSpace::Mapping, 1> InvalidCurrentOverlays {{
    {GuestBase, 0, Protection, reinterpret_cast<std::uintptr_t>(InvalidCurrentOverlayOwner.get()), InvalidCurrentOverlayOwner},
  }};
  REQUIRE(OverlaySpace.PrepareCurrentOverlays(InvalidCurrentOverlays, false, CurrentPrepared) == -EINVAL, 53,
          "invalid current overlay unexpectedly succeeded");
  InvalidCurrentOverlays = {};
  InvalidCurrentOverlayOwner.reset();
  REQUIRE(InvalidCurrentOverlayLifetime.Destructions == 1 && !InvalidCurrentOverlayLifetime.DestroyedUnderGuard, 54,
          "failed current overlay retained its owner or released it under the guard");
  Translation = Translate(OverlaySpace, GuestBase, PageSize);
  REQUIRE(Translation.Kind == WasmGuestAddressSpace::CheckKind::None && Translation.HostAddress == OverlayBaseHost,
          55, "current overlay preparation published early or changed the live map");

  std::vector<WasmGuestAddressSpace::Mapping> CapturedBeforeCurrentOverlay;
  REQUIRE(OverlaySpace.CaptureMappings(CapturedBeforeCurrentOverlay) == 0, 56, "capturing the current mapping snapshot failed");
  REQUIRE(CapturedBeforeCurrentOverlay.size() == 3 && CapturedBeforeCurrentOverlay[0].Base == GuestBase &&
            CapturedBeforeCurrentOverlay[0].Length == PageSize &&
            CapturedBeforeCurrentOverlay[0].BackingBase == std::optional<uint64_t> {OverlayBaseHost} &&
            CapturedBeforeCurrentOverlay[1].Base == GuestBase + PageSize &&
            CapturedBeforeCurrentOverlay[1].BackingBase == std::optional<uint64_t> {FinalOverlayHost} &&
            CapturedBeforeCurrentOverlay[2].Base == GuestBase + PageSize * 2 &&
            CapturedBeforeCurrentOverlay[2].BackingBase == std::optional<uint64_t> {OverlayBaseHost + PageSize * 2},
          57, "captured mappings were not sorted with explicit backing bases");
  REQUIRE(OverlaySpace.PublishMappings(std::move(CurrentPrepared)) == 0, 58,
          "valid prepared current overlay was lost after failed replacement");
  Translation = Translate(OverlaySpace, GuestBase, PageSize);
  REQUIRE(Translation.Kind == WasmGuestAddressSpace::CheckKind::None && Translation.HostAddress == CurrentOverlayHost,
          59, "published current overlay was not applied");
  {
    FEXCore::CPU::WasmGuestMemoryGuard Guard;
    REQUIRE(OverlaySpace.PermissionsEnabledLocked(Guard), 60,
            "PrepareCurrentOverlays disabled already-enabled permissions");
  }
  std::vector<WasmGuestAddressSpace::Mapping> CapturedCurrentOverlay;
  REQUIRE(OverlaySpace.CaptureMappings(CapturedCurrentOverlay) == 0, 61, "capturing published overlays failed");
  REQUIRE(CapturedCurrentOverlay.size() == 3 && CapturedCurrentOverlay[0].BackingBase ==
            std::optional<uint64_t> {CurrentOverlayHost} && CapturedCurrentOverlay[1].BackingBase ==
            std::optional<uint64_t> {FinalOverlayHost},
          62, "capture did not reflect the published overlay snapshot");

  REQUIRE(OverlaySpace.Unmap(GuestBase, PageSize * 3) == 0, 50, "overlay result unmap failed");
  OverlayBaseMappings = {};
  CurrentOverlays = {};
  CurrentOverlayOwner.reset();
  OverlayBaseOwner.reset();
  FinalOverlayOwner.reset();
  REQUIRE(OverlayBaseLifetime.Destructions == 0 && CurrentOverlayLifetime.Destructions == 0 &&
            FinalOverlayLifetime.Destructions == 0,
          63, "captured snapshots did not retain their backing owners after unmap");
  CapturedBeforeCurrentOverlay.clear();
  CapturedCurrentOverlay.clear();
  REQUIRE(OverlayBaseLifetime.Destructions == 1 && FinalOverlayLifetime.Destructions == 1 &&
            CurrentOverlayLifetime.Destructions == 1 && !OverlayBaseLifetime.DestroyedUnderGuard &&
            !FinalOverlayLifetime.DestroyedUnderGuard && !CurrentOverlayLifetime.DestroyedUnderGuard,
          64, "published/captured overlay owners were not released after final snapshot release");

  WasmGuestAddressSpace EarlyPermissionSpace;
  REQUIRE(EarlyPermissionSpace.Map(GuestBase, PageSize, WasmGuestAddressSpace::Read) == 0, 65,
          "legacy map setup for permission enable failed");
  {
    FEXCore::CPU::WasmGuestMemoryGuard Guard;
    REQUIRE(!EarlyPermissionSpace.PermissionsEnabledLocked(Guard), 66,
            "legacy Map unexpectedly enabled full-snapshot permissions");
  }
  WasmGuestAddressSpace::PreparedMappings EnablePrepared;
  REQUIRE(EarlyPermissionSpace.PrepareCurrentOverlays({}, true, EnablePrepared) == 0, 67,
          "preparing permission enable over current snapshot failed");
  {
    FEXCore::CPU::WasmGuestMemoryGuard Guard;
    REQUIRE(!EarlyPermissionSpace.PermissionsEnabledLocked(Guard), 68,
            "PrepareCurrentOverlays enabled permissions before publish");
  }
  REQUIRE(EarlyPermissionSpace.PublishMappings(std::move(EnablePrepared)) == 0, 69,
          "publishing permission enable failed");
  {
    FEXCore::CPU::WasmGuestMemoryGuard Guard;
    REQUIRE(EarlyPermissionSpace.PermissionsEnabledLocked(Guard), 70,
            "published current overlays did not enable permissions when requested");
  }

  // Equal get() values do not imply shared ownership. Such adjacent mappings
  // must remain separate even when their host backing addresses are contiguous.
  auto* SharedAddressBacking = new std::byte[PageSize * 2];
  const uint64_t SharedAddress = reinterpret_cast<std::uintptr_t>(SharedAddressBacking);
  std::shared_ptr<void> DistinctOwnerA {SharedAddressBacking, [](void*) noexcept {}};
  std::shared_ptr<void> DistinctOwnerB {SharedAddressBacking, [](void*) noexcept {}};
  REQUIRE(DistinctOwnerA.get() == DistinctOwnerB.get() &&
            (DistinctOwnerA.owner_before(DistinctOwnerB) || DistinctOwnerB.owner_before(DistinctOwnerA)),
          32, "distinct-control-block test setup failed");
  {
    WasmGuestAddressSpace DistinctOwnerSpace;
    REQUIRE(DistinctOwnerSpace.MapBacking(GuestBase, SharedAddress, PageSize, WasmGuestAddressSpace::Read, false,
                                          DistinctOwnerA) == 0,
            33, "first distinct-owner mapping failed");
    REQUIRE(DistinctOwnerSpace.MapBacking(GuestBase + PageSize, SharedAddress + PageSize, PageSize,
                                          WasmGuestAddressSpace::Read, false, DistinctOwnerB) == 0,
            34, "second distinct-owner mapping failed");
    Translation = Translate(DistinctOwnerSpace, GuestBase, PageSize * 2);
    REQUIRE(Translation.Kind == WasmGuestAddressSpace::CheckKind::None && Translation.Length == PageSize, 35,
            "distinct owners with equal get() pointers were incorrectly merged");
    REQUIRE(DistinctOwnerSpace.Unmap(GuestBase, PageSize * 2) == 0, 36, "distinct-owner unmap failed");
  }
  DistinctOwnerA.reset();
  DistinctOwnerB.reset();
  delete[] SharedAddressBacking;

  // Short file-growth rollback can end exactly at the original BusError VMA's
  // boundary even when unrelated mappings follow after a gap. The EOF split
  // must not require that boundary to be the final region in the snapshot.
  char TempPath[] = "/tmp/fex-guest-growth-XXXXXX";
  const int FileFD = ::mkstemp(TempPath);
  REQUIRE(FileFD >= 0, 71, "could not create file-growth test file");
  (void)::unlink(TempPath);
  REQUIRE(::ftruncate(FileFD, PageSize) == 0, 72, "could not size file-growth test file");
  auto FileInfo = FEXCore::CPU::WasmGuestBacking::OpenFileSource(FileFD, true, true);
  REQUIRE(FileInfo.has_value() && FileInfo->FileSource->IsRegularFile(), 73, "could not retain file-growth source");
  REQUIRE(::close(FileFD) == 0, 74, "could not close original file-growth descriptor");

  Lifetime GrowthOverlayLifetime;
  Lifetime TrailingMappingLifetime;
  auto GrowthOverlayOwner = MakeOwnedBacking(PageSize * 2, GrowthOverlayLifetime);
  auto TrailingMappingOwner = MakeOwnedBacking(PageSize, TrailingMappingLifetime);
  const uint64_t GrowthOverlayHost = reinterpret_cast<std::uintptr_t>(GrowthOverlayOwner.get());
  const uint64_t TrailingMappingHost = reinterpret_cast<std::uintptr_t>(TrailingMappingOwner.get());
  WasmGuestAddressSpace::Mapping OriginalBusError;
  OriginalBusError.Base = GuestBase;
  OriginalBusError.Length = PageSize * 3;
  OriginalBusError.Protection = Protection;
  OriginalBusError.BackingBase = 0;
  OriginalBusError.BusError = true;
  OriginalBusError.MaximumProtection = Protection;
  OriginalBusError.Shared = true;
  OriginalBusError.FileSource = FileInfo->FileSource;
  WasmGuestAddressSpace::Mapping TrailingMapping;
  TrailingMapping.Base = GuestBase + PageSize * 4;
  TrailingMapping.Length = PageSize;
  TrailingMapping.Protection = Protection;
  TrailingMapping.BackingBase = TrailingMappingHost;
  TrailingMapping.BackingOwner = TrailingMappingOwner;
  TrailingMapping.MaximumProtection = Protection;
  std::array<WasmGuestAddressSpace::Mapping, 2> GrowthBaseMappings {OriginalBusError, TrailingMapping};
  WasmGuestAddressSpace GrowthSpace;
  WasmGuestAddressSpace::PreparedMappings GrowthBasePrepared;
  REQUIRE(GrowthSpace.PrepareMappings(GrowthBaseMappings, GrowthBasePrepared) == 0, 75,
          "could not prepare file-growth mappings");
  REQUIRE(GrowthSpace.PublishMappings(std::move(GrowthBasePrepared)) == 0, 76,
          "could not publish file-growth mappings");

  WasmGuestAddressSpace::Mapping GrowthOverlay;
  GrowthOverlay.Base = GuestBase + PageSize;
  GrowthOverlay.Length = PageSize * 2;
  GrowthOverlay.Protection = Protection;
  GrowthOverlay.BackingBase = GrowthOverlayHost;
  GrowthOverlay.BackingOwner = GrowthOverlayOwner;
  GrowthOverlay.MaximumProtection = Protection;
  GrowthOverlay.Shared = true;
  GrowthOverlay.FileSource = FileInfo->FileSource;
  GrowthOverlay.FileOffset = PageSize;
  std::array<WasmGuestAddressSpace::Mapping, 1> GrowthOverlays {GrowthOverlay};
  WasmGuestAddressSpace::PreparedMappings GrowthPrepared;
  REQUIRE(GrowthSpace.PrepareCurrentFileGrowthOverlays(GrowthOverlays, FileInfo->FileSource->GetDevice(),
                                                       FileInfo->FileSource->GetInode(), PageSize, PageSize * 3,
                                                       GrowthPrepared) == 0,
          77, "could not prepare file-growth overlay transaction");
  {
    FEXCore::CPU::WasmGuestMemoryGuard Guard;
    GrowthSpace.FinalizePreparedFileGrowth(GrowthPrepared, PageSize * 2, Guard);
  }
  REQUIRE(GrowthSpace.PublishMappings(std::move(GrowthPrepared)) == 0, 78,
          "could not publish short file-growth rollback");
  {
    FEXCore::CPU::WasmGuestMemoryGuard Guard;
    REQUIRE(GrowthSpace.CheckLocked(GuestBase + PageSize, 1, WasmGuestAddressSpace::Read, Guard).Kind ==
              WasmGuestAddressSpace::CheckKind::None,
            79, "successfully grown file page was rolled back");
    REQUIRE(GrowthSpace.CheckLocked(GuestBase + PageSize * 2, 1, WasmGuestAddressSpace::Read, Guard).Kind ==
              WasmGuestAddressSpace::CheckKind::BusError,
            80, "short-write suffix did not restore its original BusError mapping");
    const auto Later = GrowthSpace.TranslateLocked(GuestBase + PageSize * 4, 1, WasmGuestAddressSpace::Read, Guard);
    REQUIRE(Later.Kind == WasmGuestAddressSpace::CheckKind::None && Later.HostAddress == TrailingMappingHost,
            81, "short-write rollback changed a later mapping beyond the gap");
  }

  // A BusError region has no host backing. Its HostBase is a sentinel and
  // must not participate in translated-host-address alias detection.
  WasmGuestAddressSpace::Mapping HugeBusError;
  HugeBusError.Base = PageSize;
  HugeBusError.Length = (SharedAddress + PageSize - 1) & ~(PageSize - 1);
  HugeBusError.Protection = Protection;
  HugeBusError.BackingBase = 0;
  HugeBusError.BusError = true;
  HugeBusError.MaximumProtection = Protection;
  WasmGuestAddressSpace BusErrorAliasSpace;
  WasmGuestAddressSpace::PreparedMappings BusErrorPrepared;
  REQUIRE(BusErrorAliasSpace.PrepareMappings(std::span {&HugeBusError, 1}, BusErrorPrepared) == 0, 82,
          "could not prepare synthetic BusError alias range");
  REQUIRE(BusErrorAliasSpace.PublishMappings(std::move(BusErrorPrepared)) == 0, 83,
          "could not publish synthetic BusError alias range");
  {
    FEXCore::CPU::WasmGuestMemoryGuard Guard;
    REQUIRE(!BusErrorAliasSpace.HasOtherFutexAliasLocked(GuestBase, SharedAddress, sizeof(std::uint32_t), Guard), 84,
            "BusError sentinel was reported as a host backing alias");
  }

  Lifetime AliasLifetime;
  auto AliasOwner = MakeOwnedBacking(PageSize, AliasLifetime);
  const uint64_t AliasHost = reinterpret_cast<std::uintptr_t>(AliasOwner.get());
  WasmGuestAddressSpace RealAliasSpace;
  REQUIRE(RealAliasSpace.MapBacking(GuestBase, AliasHost, PageSize, Protection, false, AliasOwner) == 0, 85,
          "could not map primary futex backing");
  REQUIRE(RealAliasSpace.MapBacking(GuestBase + PageSize * 2, AliasHost, PageSize, Protection, false, AliasOwner) == 0,
          86, "could not map aliased futex backing");
  {
    FEXCore::CPU::WasmGuestMemoryGuard Guard;
    REQUIRE(RealAliasSpace.HasOtherFutexAliasLocked(GuestBase + 128, AliasHost + 128, sizeof(std::uint32_t), Guard), 87,
            "real translated host alias was not detected");
  }
  return 0;
}
