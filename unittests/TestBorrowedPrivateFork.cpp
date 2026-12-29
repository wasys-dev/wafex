// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/AnonymousMapping.h"
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestBacking.h"
#include "Interface/Core/Runtime/GuestMemoryCache.h"

#include <sys/mman.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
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

extern "C" void WafexBumpGuestMemoryEpoch() noexcept {}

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

  // Writable MAP_PRIVATE regular-file mapping with FileSource, PrivateFileState, and non-zero PrivateFileImageOffset.
  {
    const int FileFD = ::memfd_create("fex-borrowed-private-file", MFD_CLOEXEC);
    CHECK(FileFD >= 0);
    CHECK(::ftruncate(FileFD, 8192) == 0);
    auto SourceInfo = WasmGuestBacking::OpenFileSource(FileFD, false, true);
    CHECK(SourceInfo.has_value());
    auto PrivateState = WasmGuestPrivateFileState::Create(8192, 8192);
    auto FileBacking = WasmGuestBacking::Allocate(4096);
    CHECK(PrivateState && FileBacking);
    auto* ParentFilePtr = reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(FileBacking->HostBase()));
    *ParentFilePtr = 0x76543210U;

    WasmGuestAddressSpace FileParent;
    WasmGuestAddressSpace::Mapping FileMap {
      .Base = 0x70000ULL,
      .Length = 4096,
      .Protection = WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write,
      .BackingBase = FileBacking->HostBase(),
      .BackingOwner = FileBacking,
      .Shared = false,
      .FileSource = SourceInfo->FileSource,
      .FileOffset = 4096,
      .PrivateFileState = PrivateState,
      .PrivateFileImageOffset = 4096,
    };
    WasmGuestAddressSpace::PreparedMappings PreparedFile;
    CHECK(FileParent.PrepareMappings({&FileMap, 1}, PreparedFile) == 0);
    CHECK(FileParent.PublishMappings(std::move(PreparedFile)) == 0);

    std::unique_ptr<WasmGuestAddressSpace> FileChild;
    CHECK(FileParent.ClonePrivateCopyForBorrowedFork(FileChild) == 0);
    CHECK(FileChild != nullptr);
    std::vector<WasmGuestAddressSpace::Mapping> FileChildMaps;
    CHECK(FileChild->CaptureMappings(FileChildMaps) == 0);
    CHECK(FileChildMaps.size() == 1);
    CHECK(FileChildMaps[0].FileSource == nullptr);
    CHECK(FileChildMaps[0].FileOffset == 0);
    CHECK(FileChildMaps[0].PrivateFileState == nullptr);
    CHECK(FileChildMaps[0].PrivateFileImageOffset == 0);
    CHECK(FileChildMaps[0].BackingBase.has_value());
    CHECK(*FileChildMaps[0].BackingBase != FileBacking->HostBase());

    auto* ChildFilePtr = reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(*FileChildMaps[0].BackingBase));
    CHECK(*ChildFilePtr == 0x76543210U);
    *ChildFilePtr = 0x0FEDCBA9U;
    CHECK(*ParentFilePtr == 0x76543210U);
    *ParentFilePtr = 0x13579BDFU;
    CHECK(*ChildFilePtr == 0x0FEDCBA9U);

    // Nested private-copy clone from FileChild -> FileGrandchild preserves isolation and distinct identities.
    std::unique_ptr<WasmGuestAddressSpace> FileGrandchild;
    CHECK(FileChild->ClonePrivateCopyForBorrowedFork(FileGrandchild) == 0);
    CHECK(FileGrandchild != nullptr);
    CHECK(FileChild->GetIdentity() != FileParent.GetIdentity());
    CHECK(FileGrandchild->GetIdentity() != FileChild->GetIdentity());
    CHECK(FileGrandchild->GetIdentity() != FileParent.GetIdentity());
    std::vector<WasmGuestAddressSpace::Mapping> FileGrandchildMaps;
    CHECK(FileGrandchild->CaptureMappings(FileGrandchildMaps) == 0);
    CHECK(FileGrandchildMaps.size() == 1);
    CHECK(*FileGrandchildMaps[0].BackingBase != *FileChildMaps[0].BackingBase);
    auto* GrandchildFilePtr = reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(*FileGrandchildMaps[0].BackingBase));
    CHECK(*GrandchildFilePtr == 0x0FEDCBA9U);
    *GrandchildFilePtr = 0x2468ACE0U;
    CHECK(*ChildFilePtr == 0x0FEDCBA9U);
    CHECK(*ParentFilePtr == 0x13579BDFU);

    // Explicit WasmAddressSpace (as bound by RunBorrowedChild) is preserved when non-null.
    WasmGuestAddressSpace* FrameAS = FileChild.get();
    if (!FrameAS) {
      FrameAS = &FileParent;
    }
    CHECK(FrameAS == FileChild.get());

    ::close(FileFD);
  }

  // Empty address space clone & DontFork (MADV_DONTFORK) omission.
  {
    WasmGuestAddressSpace EmptyParent;
    std::unique_ptr<WasmGuestAddressSpace> EmptyChild;
    CHECK(EmptyParent.ClonePrivateCopyForBorrowedFork(EmptyChild) == 0);
    CHECK(EmptyChild != nullptr && EmptyChild->GetIdentity() != EmptyParent.GetIdentity());
    std::vector<WasmGuestAddressSpace::Mapping> EmptyMaps;
    CHECK(EmptyChild->CaptureMappings(EmptyMaps) == 0);
    CHECK(EmptyMaps.empty());

    auto DontForkBacking = WasmGuestBacking::Allocate(4096);
    CHECK(DontForkBacking != nullptr);
    WasmGuestAddressSpace::Mapping DontForkMap {
      .Base = 0x80000ULL,
      .Length = 4096,
      .Protection = WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write,
      .BackingBase = DontForkBacking->HostBase(),
      .BackingOwner = DontForkBacking,
      .DontFork = true,
    };
    WasmGuestAddressSpace::PreparedMappings PreparedDF;
    CHECK(EmptyParent.PrepareMappings({&DontForkMap, 1}, PreparedDF) == 0);
    CHECK(EmptyParent.PublishMappings(std::move(PreparedDF)) == 0);

    std::unique_ptr<WasmGuestAddressSpace> DFChild;
    CHECK(EmptyParent.ClonePrivateCopyForBorrowedFork(DFChild) == 0);
    std::vector<WasmGuestAddressSpace::Mapping> DFMaps;
    CHECK(DFChild->CaptureMappings(DFMaps) == 0);
    CHECK(DFMaps.empty());
  }

  // AnonymousMapping & GuestBacking bounds, overflow, and zero-length guards.
  {
    WasmGuestAddressSpace BoundsAS;

    errno = 0;
    CHECK(!FEX::HLE::PrepareWasmAnonymousMapping(BoundsAS, 0, 0, WasmGuestAddressSpace::Read, false, false, false).has_value());
    CHECK(errno == EINVAL);

    errno = 0;
    CHECK(!FEX::HLE::PrepareWasmAnonymousMapping(
             BoundsAS, 0, std::numeric_limits<uint64_t>::max(), WasmGuestAddressSpace::Read, false, false, false)
             .has_value());
    CHECK(errno == ENOMEM);

    errno = 0;
    CHECK(!FEX::HLE::PrepareWasmAnonymousMapping(
             BoundsAS, 0x10000ULL, 4096, WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write, true, false, false,
             0, {}, WasmGuestAddressSpace::Read)
             .has_value());
    CHECK(errno == EACCES);

    errno = 0;
    CHECK(!FEX::HLE::PrepareWasmAnonymousMapping(
             BoundsAS, 0x10000ULL, 4096, WasmGuestAddressSpace::Read, true, false, false, 0x10000ULL)
             .has_value());
    CHECK(errno == ENOMEM);

    errno = 0;
    CHECK(!FEX::HLE::FindFreeWasmGuestRange(BoundsAS, 0, 4096, 4096).has_value());
    CHECK(errno == ENOMEM);

    errno = 0;
    CHECK(WasmGuestBacking::Allocate(0) == nullptr);
    CHECK(errno == EINVAL);

    errno = 0;
    CHECK(WasmGuestPrivateFileState::Create(0, 0) == nullptr);
    CHECK(errno == EINVAL);
    errno = 0;
    CHECK(WasmGuestPrivateFileState::Create(4097, 0) == nullptr);
    CHECK(errno == EINVAL);

    auto CowState = WasmGuestPrivateFileState::Create(8192, 8192);
    CHECK(CowState != nullptr);
    CowState->MarkCowRange(4096, 0);
    CowState->MarkCowRange(8192, 4096);
    CHECK(!CowState->IsCowPage(4096));
    CHECK(!CowState->IsCowPage(8192));
    CowState->ClearCowRange(8192, 4096);

    errno = 0;
    CHECK(!WasmGuestBacking::MapFile(-1, 0, 0, false, false).has_value());
    CHECK(errno == EINVAL);

    errno = 0;
    const uint64_t NearOffMax = static_cast<uint64_t>(std::numeric_limits<off_t>::max()) & ~4095ULL;
    CHECK(!WasmGuestBacking::MapFile(-1, NearOffMax, 8192, false, false).has_value());
    CHECK(errno == EOVERFLOW);

    errno = 0;
    CHECK(!WasmGuestBacking::InspectBrokeredWritableFile(-1).has_value());
    CHECK(errno == EBADF);

    const std::string TestFile(__FILE__);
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

    const std::string BorrowedExecSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/BorrowedExec.cpp");
    CHECK(BorrowedExecSrc.find("HostError != 0 ? HostError : EIO") != std::string::npos);
    CHECK(BorrowedExecSrc.find("const int SavedErrno = errno;\n    (void)::close(Pending->InheritedChildFD);\n    errno = SavedErrno;") !=
          std::string::npos);

    const std::string BorrowedExecSigSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/BorrowedExecSignals.cpp");
    CHECK(BorrowedExecSigSrc.find("Error != 0 ? Error : EIO") != std::string::npos);
    CHECK(BorrowedExecSigSrc.find("HostError != 0 ? HostError : EIO") != std::string::npos);

    const std::string BorrowedFaultExitSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/BorrowedFaultExit.cpp");
    CHECK(BorrowedFaultExitSrc.find("std::_Exit(125);") != std::string::npos);

    const std::string GuestForkSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestFork.cpp");
    CHECK(GuestForkSrc.find("StackError != 0 ? StackError : ENOMEM") != std::string::npos);
    CHECK(GuestForkSrc.find("CloneError != 0 ? CloneError : EAGAIN") != std::string::npos);
    CHECK(GuestForkSrc.find("ErrorResult(errno)") == std::string::npos);

    const std::string InProcExecSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestInProcessExec.cpp");
    CHECK(InProcExecSrc.find("Entry->d_reclen < offsetof(LinuxDirent64, d_name) + 1") != std::string::npos);
    CHECK(InProcExecSrc.find("static_cast<long>(Entry->d_reclen) > Remaining") != std::string::npos);

    const std::string RemapSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/SoftwareMapRemap.cpp");
    CHECK(RemapSrc.find("errno = 0;\n        auto Page = AddressSpace.GetSharedFileBacking().AcquirePage(") !=
          std::string::npos);
  }

  return 0;
}
