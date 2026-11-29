// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestAddressSpace.h"
#include "FEXWasm/GuestBacking.h"
#include "FEXWasm/GuestMemoryCache.h"

#include <sys/mman.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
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
  using namespace FEXCore::CPU;

  auto WritableBacking = WasmGuestBacking::Allocate(4096);
  auto WipeBacking = WasmGuestBacking::Allocate(4096);
  auto DontForkBacking = WasmGuestBacking::Allocate(4096);
  auto ReadOnlyBacking = WasmGuestBacking::Allocate(4096);
  auto SharedBacking = WasmGuestBacking::Allocate(4096, true);
  CHECK(WritableBacking && WipeBacking && DontForkBacking && ReadOnlyBacking && SharedBacking);

  auto* ParentRW = reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(WritableBacking->HostBase()));
  auto* ParentWipe = reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(WipeBacking->HostBase()));
  auto* ParentRO = reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(ReadOnlyBacking->HostBase()));
  auto* ParentShared = reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(SharedBacking->HostBase()));

  *ParentRW = 0x11223344U;
  *ParentWipe = 0x55667788U;
  *ParentRO = 0x99AABBCCU;
  *ParentShared = 0xDDEEFF00U;

  WasmGuestAddressSpace Parent;
  {
    WasmGuestAddressSpace::Mapping Maps[6] {
      {
        .Base = 0x10000ULL,
        .Length = 4096,
        .Protection = WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write,
        .BackingBase = WritableBacking->HostBase(),
        .BackingOwner = WritableBacking,
      },
      {
        .Base = 0x20000ULL,
        .Length = 4096,
        .Protection = WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write,
        .BackingBase = WipeBacking->HostBase(),
        .BackingOwner = WipeBacking,
        .WipeOnFork = true,
      },
      {
        .Base = 0x30000ULL,
        .Length = 4096,
        .Protection = WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write,
        .BackingBase = DontForkBacking->HostBase(),
        .BackingOwner = DontForkBacking,
        .DontFork = true,
      },
      {
        .Base = 0x40000ULL,
        .Length = 4096,
        .Protection = WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Execute,
        .BackingBase = ReadOnlyBacking->HostBase(),
        .BackingOwner = ReadOnlyBacking,
      },
      {
        .Base = 0x50000ULL,
        .Length = 4096,
        .Protection = WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write,
        .BackingBase = SharedBacking->HostBase(),
        .BackingOwner = SharedBacking,
        .Shared = true,
      },
      {
        .Base = 0x60000ULL,
        .Length = 4096,
        .Protection = WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write,
        .BackingBase = std::nullopt,
        .LazyUnbacked = true,
      },
    };
    WasmGuestAddressSpace::PreparedMappings Prepared;
    CHECK(Parent.PrepareMappings(Maps, Prepared) == 0);
    CHECK(Parent.PublishMappings(std::move(Prepared)) == 0);
  }

  std::unique_ptr<WasmGuestAddressSpace> Child;
  CHECK(Parent.ClonePrivateCopyForBorrowedFork(Child) == 0);
  CHECK(Child != nullptr);

  std::vector<WasmGuestAddressSpace::Mapping> ChildMaps;
  bool ChildPerms = false;
  CHECK(Child->CaptureMappings(ChildMaps, &ChildPerms) == 0);
  CHECK(ChildPerms);
  // 0x30000 (DontFork) is excluded -> 5 regions remain.
  CHECK(ChildMaps.size() == 5);

  // 0x10000: private-copied and isolated from parent.
  CHECK(ChildMaps[0].Base == 0x10000ULL);
  CHECK(ChildMaps[0].BackingBase.has_value());
  CHECK(*ChildMaps[0].BackingBase != WritableBacking->HostBase());
  auto* ChildRW = reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(*ChildMaps[0].BackingBase));
  CHECK(*ChildRW == 0x11223344U);
  *ChildRW = 0xCAFEBABEU;
  CHECK(*ParentRW == 0x11223344U);
  *ParentRW = 0xDEAD0001U;
  CHECK(*ChildRW == 0xCAFEBABEU);

  // 0x20000: WipeOnFork private-copied and zeroed.
  CHECK(ChildMaps[1].Base == 0x20000ULL);
  CHECK(ChildMaps[1].BackingBase.has_value());
  CHECK(*ChildMaps[1].BackingBase != WipeBacking->HostBase());
  auto* ChildWipe = reinterpret_cast<const uint32_t*>(static_cast<uintptr_t>(*ChildMaps[1].BackingBase));
  CHECK(*ChildWipe == 0U);
  CHECK(*ParentWipe == 0x55667788U);

  // 0x40000: Read/Execute zero-copy shared.
  CHECK(ChildMaps[2].Base == 0x40000ULL);
  CHECK(ChildMaps[2].BackingBase == ReadOnlyBacking->HostBase());

  // 0x50000: MAP_SHARED zero-copy shared.
  CHECK(ChildMaps[3].Base == 0x50000ULL);
  CHECK(ChildMaps[3].BackingBase == SharedBacking->HostBase());
  auto* ChildShared = reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(*ChildMaps[3].BackingBase));
  *ChildShared = 0x12345678U;
  CHECK(*ParentShared == 0x12345678U);

  // 0x60000: LazyUnbacked zero-copy shared.
  CHECK(ChildMaps[4].Base == 0x60000ULL);
  CHECK(ChildMaps[4].LazyUnbacked);
  CHECK(!ChildMaps[4].BackingBase.has_value());

  // Nested double-fork clone from Child -> Grandchild.
  std::unique_ptr<WasmGuestAddressSpace> Grandchild;
  CHECK(Child->ClonePrivateCopyForBorrowedFork(Grandchild) == 0);
  CHECK(Grandchild != nullptr);
  std::vector<WasmGuestAddressSpace::Mapping> GrandchildMaps;
  CHECK(Grandchild->CaptureMappings(GrandchildMaps) == 0);
  CHECK(GrandchildMaps.size() == 5);
  CHECK(*GrandchildMaps[0].BackingBase != *ChildMaps[0].BackingBase);
  auto* GrandchildRW = reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(*GrandchildMaps[0].BackingBase));
  CHECK(*GrandchildRW == 0xCAFEBABEU);
  *GrandchildRW = 0xBEEF0002U;
  CHECK(*ChildRW == 0xCAFEBABEU);
  CHECK(*ParentRW == 0xDEAD0001U);

  return 0;
}
